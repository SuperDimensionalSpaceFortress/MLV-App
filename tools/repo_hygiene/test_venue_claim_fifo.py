"""Tests for VENUE-CLAIM-FIFO-1: the ticketed claim queue in tools/profiling/dual-venue/VenueChain.psm1 and its use in Invoke-VenueChain.ps1.

WHAT IS PINNED (the claim was a 30 s polling race with no FIFO: PLAYBACK-CPU-PACE-GAP-1 r5 q02 lost 5 handoffs in a row, 60 min, with four lanes on Bachelor)
  * (a) two ticket holders, A ticketed before B: when the claim frees, A gets it even though B polls first.
  * (b) a ticket whose owner is dead (dead pid) or silent (heartbeat) does not hold the line: the next waiter removes it, and gets the claim.
  * (c) a chain that releases the claim on GATE_BUSY keeps its ticket (the same ticket file, still ahead of the waiter behind it).
  * (d) BACK-COMPAT: a legacy (ticketless) claimant still takes a free claim; a ticket holder proceeds after it releases and never waits on a legacy waiter.
  * the claim state is visible: -ClaimStatus lists every ticket's owner run dir, pid and age; the chain logs the line on CLAIM_HELD.
  * the chain wires it: first-come-first-served across real chain processes, the ticket kept across a GATE_BUSY under claim, a dead ticket removed and logged.
  * r2 (keys on d40e8664): (B1) the keep is counted: ONE kept cycle (-TicketKeepMax), then the next GATE_BUSY under the claim drops the ticket so a ready follower
    takes the claim; (B2) a ticket's probe-phase window is derived from the probe's real upper bound (the chain passes -MaxAdmissionWaitSec to the probe), so a live
    head 700 s into a long probe is not stale while a dead pid still is at once; equal-tick tickets sort by pid then start ticks, never by enumeration order.
  * r3 (hub-found blocker on 65f46ac2, r8v on Bachelor): the chain's -MaxAdmissionWaitSec reached only the FAKE probe; the real Wait-VenueQuiet.ps1 declared no such parameter, so
    every quiet probe failed binding. Now: every -Name the chain passes is a declared Live parameter of the real probe (PowerShell AST on both sides), the probe forwards the
    bound to um-run.ps1 (AST over the call), and the real script binds it (and range-checks it) when run against a nonexistent scratch share.

Offline only: the claim and ticket folders live in a temp dir, Wait-VenueQuiet and Invoke-VenueLeg are the fakes of test_venue_chain_runner.py, and the clock of
the ticket logic is injected (-NowUtc) so no test waits for a real heartbeat to expire. The module tests are deterministic. The chain-process FIFO test races
real processes: on the pre-FIFO code it failed 4 runs of 4 (the later arrival polls every 1 s, the earlier one every 5-6 s, so the later one takes the claim); on this code it passed every run.
VENUE_CLAIM_FIFO_DV_DIR points the whole file at another copy of tools/profiling/dual-venue (used to record the RED runs against fork/master).
Windows-only (PowerShell tools).
"""

from __future__ import annotations

import json
import os
import re
import subprocess
import tempfile
import threading
import time
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path


def _ps_remove_with_retry(path_expr: str) -> str:
    """Retry Remove-Item up to 20 times (21 attempts, 25ms backoff) for transient Windows file locks."""
    return (
        f"for ($ri = 0; $ri -lt 21; $ri++) {{ try {{ Remove-Item -LiteralPath {path_expr} -Force -ErrorAction Stop; break }} "
        f"catch {{ if ($ri -eq 20) {{ throw }}; Start-Sleep -Milliseconds 25 }} }}"
    )

from tools.repo_hygiene import test_venue_chain_runner as base
from tools.repo_hygiene.venue_fixture_modules import copy_with_siblings

DV = Path(os.environ["VENUE_CLAIM_FIFO_DV_DIR"]) if os.environ.get("VENUE_CLAIM_FIFO_DV_DIR") else base.DV
RUNNER = DV / "Invoke-VenueChain.ps1"
MODULE = DV / "VenueChain.psm1"
QUIET = DV / "Wait-VenueQuiet.ps1"
UM_RUN = DV.parent / "um-run.ps1"
PWSH = base.PWSH
requires_windows_pwsh = base.requires_windows_pwsh
CHILD_STOP_BOUND = 30.0


def run_by(fn, clock, deadline: float, join=None):
    """fn() on a daemon thread, given only until `deadline` (on `clock`): TimeoutError when the deadline has passed before the call starts, before it returns, or when it
    returned (a value or an exception) at or past it. So a look that never returns (a stuck directory read) is reported at the deadline, never waited on (adversary 973451be A2);
    a look started at 59.9 s of a 60 s bound is given 0.1 s, never a fresh full allowance (adversary c7c28256 A4); the worker asks the clock again before it calls fn, so a
    thread the scheduler starts late never makes its call past it; and the worker stamps the clock when fn ENDS, so a value that arrived at or past the deadline but before the
    parent looked at it is refused (adversary e5e14112 A07: a done file read at 60.1 s of a 60 s bound was accepted). join(thread, timeout) is the fake-clock seam (default
    Thread.join)."""
    if clock() >= deadline:
        raise TimeoutError("the deadline passed before the call started")
    box: dict = {}
    def run() -> None:
        if clock() >= deadline:
            return
        try:
            v = fn()
        except BaseException as exc:   # handed to the caller
            box["r"] = ("e", exc, clock())   # one assignment, stamped when the call ended
            return
        box["r"] = ("v", v, clock())
    th = threading.Thread(target=run, daemon=True)
    th.start()
    (join or (lambda t, s: t.join(s)))(th, max(0.0, deadline - clock()))
    r = box.get("r")
    if r is None:
        raise TimeoutError("the call did not return before its deadline")
    kind, v, ended = r
    if ended >= deadline:
        raise TimeoutError(f"the call returned {ended - deadline:.3f} s past its deadline")
    if kind == "e":
        raise v
    return v


def stop_children(children: list, bound: float = CHILD_STOP_BOUND, clock=time.monotonic, kill_all=None) -> list[str]:
    """Kill every child still running and wait for each, all within ONE bound that starts on entry; never raises, returns what failed. Adversary c7c28256 A8: a kill that raised
    (PermissionError) left the later children unvisited, and an unbounded wait() on a child pending on I/O hung the teardown. Adversary e5e14112 A09: the bound started only
    after the kills (a 45 s kill made it 75 s), so the kills now run concurrently, each on its own thread, inside the same bound; and the list is DETACHED (emptied) on entry, so
    a later teardown never opens a second bound for a child this one already named. kill_all(children, clock, deadline) -> {pid: problem} is the fake-clock seam."""
    deadline = clock() + bound
    todo = list(children)
    children[:] = []
    problems = [f"pid {pid}: {why}" for pid, why in (kill_all or _kill_all)(todo, clock, deadline).items()]
    for p in todo:
        try:
            p.wait(timeout=max(0.0, deadline - clock()))
        except subprocess.TimeoutExpired:
            problems.append(f"pid {p.pid}: still running at the {bound} s teardown bound")
        except OSError as exc:
            problems.append(f"pid {p.pid}: wait failed: {exc!r}")
    return problems


def _kill_all(todo: list, clock, deadline: float) -> dict:
    """Every child's kill on its own daemon thread, all started at once and joined by `deadline`: a kill that blocks never holds the others back or the bound past it."""
    boxes = []
    for p in todo:
        box: dict = {}
        def kill(p=p, box=box) -> None:
            try:
                if p.poll() is None:
                    p.kill()
                box["ok"] = True
            except OSError as exc:
                box["e"] = exc
        th = threading.Thread(target=kill, daemon=True)
        th.start()
        boxes.append((p, th, box))
    out = {}
    for p, th, box in boxes:
        th.join(max(0.0, deadline - clock()))
        if "e" in box:
            out[p.pid] = f"kill failed: {box['e']!r}"
        elif "ok" not in box:
            out[p.pid] = "kill did not return by the teardown bound"
    return out


def utc_iso(dt: datetime) -> str:
    return dt.astimezone(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


@requires_windows_pwsh
class VenueClaimFifoTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = Path(tempfile.mkdtemp(prefix="venue-fifo-"))
        cls.fake_quiet = cls.tmp / "fake-quiet.ps1"
        cls.fake_quiet.write_text(base.FAKE_QUIET, encoding="utf-8")
        cls.fake_leg = cls.tmp / "fake-leg.ps1"
        cls.fake_leg.write_text(base.FAKE_LEG, encoding="utf-8")
        cls.specs = []
        for name in ("fx-a", "fx-b", "fx-c"):
            p = cls.tmp / f"{name}.json"
            p.write_text(json.dumps({"schema": "mlv-app/dual-venue-leg/v1", "card": "TEST-CARD", "legId": name, "backends": ["cuda", "cpu"], "scaleFactor": 1}), encoding="utf-8")   # a spec the leg accepts: the chain runs the leg's own spec predicate before CHAIN_START (VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1)
            cls.specs.append(p)

    @classmethod
    def tearDownClass(cls) -> None:
        import shutil
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def setUp(self) -> None:
        self.case = Path(tempfile.mkdtemp(prefix="case-", dir=self.tmp))
        self.claims = self.case / "claims"
        self.claim_path = self.claims / "bachelor.claim.json"
        self.ticket_dir = self.claims / "bachelor.tickets"
        self.quiet_log = self.case / "quiet-calls.log"
        self.leg_log = self.case / "leg-calls.log"
        self._children: list[subprocess.Popen] = []

    def tearDown(self) -> None:
        problems = stop_children(self._children)   # adversary c7c28256 A8 (sibling)
        if problems:
            raise AssertionError(f"children not stopped: {problems}")

    # ---------------------------------------------------------------- helpers
    def ps(self, script: str, module: Path | None = None) -> dict:
        """Run a PowerShell scenario that imports the module and prints one JSON line last."""
        f = self.case / f"scenario-{len(list(self.case.glob('scenario-*.ps1')))}.ps1"
        f.write_text(f"$ErrorActionPreference = 'Stop'\nImport-Module '{module or MODULE}' -Force -DisableNameChecking\n$d = '{self.claims}'\n{script}\n", encoding="utf-8")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(f)], capture_output=True, text=True, timeout=120)
        if r.returncode != 0:
            raise AssertionError(f"scenario failed ({r.returncode}):\n{r.stdout}\n{r.stderr}")
        return json.loads([l for l in r.stdout.splitlines() if l.strip()][-1])

    def sleeper(self) -> subprocess.Popen:
        p = subprocess.Popen([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", "Start-Sleep -Seconds 120"])
        self._children.append(p)
        time.sleep(1.0)   # let the process exist with a readable start time
        return p

    def env(self, **extra: str) -> dict:
        e = dict(os.environ)
        e.update({"FAKE_QUIET_LOG": str(self.quiet_log), "FAKE_LEG_LOG": str(self.leg_log), "FAKE_CLAIM_PATH": str(self.claim_path), "FAKE_LEG_ROOT": str(self.case)})
        e.update(extra)
        return e

    def chain_args(self, run_dir: Path, spec: Path, claim_poll: int = 1, deadline_sec: int = 120, runner: Path | None = None, quiet: Path | None = None, extra: tuple[str, ...] = ()) -> list[str]:
        return [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(runner or RUNNER), "-Venue", "bachelor", "-LegSpec", str(spec), "-RunDir", str(run_dir),
                "-SourceCommit", base.SHA, "-BuildManifestSha256", base.MANIFEST, "-ClaimDir", str(self.claims), "-QuietScript", str(quiet or self.fake_quiet), "-LegScript", str(self.fake_leg),
                "-CooldownSec", "0", "-ClaimPollSec", str(claim_poll), "-DeadlineUtc", utc_iso(datetime.now(timezone.utc) + timedelta(seconds=deadline_sec)), *extra]

    def start_chain(self, run_dir: Path, spec: Path, claim_poll: int = 1, runner: Path | None = None, deadline_sec: int = 120, **env: str) -> subprocess.Popen:
        # stdout goes to a FILE, never a pipe: the chain echoes every log line (long paths, one line per change in the queue) and a chain whose pipe is not being drained
        # blocks on write once it is full (4 KB on Windows), so it would stall while the test waits on another chain's pipe
        out_path = self.case / f"stdout-{run_dir.name}.txt"
        with open(out_path, "w", encoding="utf-8") as out_file:
            p = subprocess.Popen(self.chain_args(run_dir, spec, claim_poll, deadline_sec=deadline_sec, runner=runner), stdout=out_file, stderr=subprocess.STDOUT, text=True, env=self.env(**env))
        p.out_path = out_path   # type: ignore[attr-defined]
        self._children.append(p)
        return p

    def finish(self, p: subprocess.Popen, timeout: float) -> str:
        """Wait for a chain started by start_chain and return everything it printed."""
        p.wait(timeout=timeout)
        return Path(p.out_path).read_text(encoding="utf-8", errors="replace")   # type: ignore[attr-defined]

    def wait_for(self, predicate, what: str, timeout: float = 60.0) -> None:
        t0 = time.time()
        while time.time() - t0 < timeout:
            if predicate():
                return
            time.sleep(0.2)
        self.fail(f"timed out waiting for {what}")

    def log_has(self, run_dir: Path, needle: str) -> bool:
        f = run_dir / "chain.log"
        return f.exists() and needle in f.read_text(encoding="utf-8")

    def chain_log(self, run_dir: Path) -> list[str]:
        return (run_dir / "chain.log").read_text(encoding="utf-8").splitlines()

    def leg_starts(self) -> list[str]:
        if not self.leg_log.exists():
            return []
        return [l.split()[2] for l in self.leg_log.read_text(encoding="utf-8").splitlines() if l.startswith("START ")]

    # ---------------------------------------------------------------- (a) first come, first served
    A_FIRST = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$b1 = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B
$claimAfterB1 = Test-Path -LiteralPath (Get-VenueClaimPath -Venue bachelor -ClaimDir $d)
$a1 = Request-VenueClaim -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Ticket $A
$b2 = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B
$rel = Release-VenueClaim -Venue bachelor -Nonce $a1.claim.nonce -ClaimDir $d
$endA = Remove-VenueTicket $A
$b3 = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B
[pscustomobject]@{ b1 = $b1.state; b1Granted = [bool]$b1.granted; b1Pos = $b1.position; claimAfterB1 = $claimAfterB1; a1 = $a1.state; a1Granted = [bool]$a1.granted
  b2 = $b2.state; b2Holder = $b2.claim.runDir; b2Pos = $b2.position; rel = $rel; endA = $endA; b3 = $b3.state; b3Granted = [bool]$b3.granted } | ConvertTo-Json -Compress
"""

    def test_a_the_oldest_ticket_gets_the_claim_even_when_the_younger_polls_first(self) -> None:
        r = self.ps(self.A_FIRST)
        self.assertEqual((r["b1"], r["b1Granted"], r["b1Pos"]), ("QUEUED", False, 2), "B polled first on a FREE claim and must wait behind A's older ticket")
        self.assertFalse(r["claimAfterB1"], "B took the claim although A's ticket is older")
        self.assertEqual((r["a1"], r["a1Granted"]), ("TAKEN", True))
        self.assertEqual((r["b2"], r["b2Holder"], r["b2Pos"]), ("QUEUED", "run-A", 2), "B must see A as the holder while A's ticket is ahead")
        self.assertEqual((r["rel"], r["endA"]), ("RELEASED", "REMOVED"))
        self.assertEqual((r["b3"], r["b3Granted"]), ("TAKEN", True), "once A is gone the next ticket gets the claim")

    def test_mutation_without_the_head_check_the_younger_waiter_wins(self) -> None:
        text = MODULE.read_text(encoding="utf-8")
        anchor = "if ($head.Count -eq 0 -or $head[0].name -cne $t.name) {"   # the head check: only the oldest READY live ticket may try the claim
        after = "if ($headAfter.Count -gt 0 -and $headAfter[0].name -cne $t.name) {"   # r7 A1: the same check made again after a grant (the claim given back when an older ready ticket is ahead): the mutant has neither
        self.assertEqual(text.count(anchor), 1, "mutation anchor moved")
        self.assertEqual(text.count(after), 1, "mutation anchor (after a grant) moved")
        mut = copy_with_siblings(MODULE, Path(tempfile.mkdtemp(prefix="mut-", dir=self.case)), text.replace(anchor, "if ($false) {").replace(after, "if ($false) {"))
        r = self.ps(self.A_FIRST, module=mut)
        self.assertTrue(r["b1Granted"], "the mutant must reproduce the race: the younger waiter that polls first takes the claim")

    # ---------------------------------------------------------------- (b) a dead or silent ticket does not hold the line
    def test_b_a_dead_owner_ticket_is_removed_and_the_next_waiter_gets_the_claim(self) -> None:
        dead, alive = self.sleeper(), self.sleeper()   # each scenario is its own short-lived pwsh, so B's ticket needs a live owner of its own
        self.ps(f"$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -OwnerPid {dead.pid}\nStart-Sleep -Milliseconds 30\n"
                f"$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d -OwnerPid {alive.pid}\n'{{}}'")
        waiting = self.ps("$B = Get-VenueTickets -Venue bachelor -ClaimDir $d | Where-Object { $_.ticket.runDir -eq 'run-B' } | Select-Object -First 1\n"
                          "$r = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket ([pscustomobject]@{ name = $B.name; path = $B.path; nonce = $B.ticket.nonce })\n"
                          "[pscustomobject]@{ state = $r.state; stale = @($r.staleTickets).Count } | ConvertTo-Json -Compress")
        self.assertEqual((waiting["state"], waiting["stale"]), ("QUEUED", 0), "A is alive: B must wait")
        dead.kill(); dead.wait()
        r = self.ps("$B = Get-VenueTickets -Venue bachelor -ClaimDir $d | Where-Object { $_.ticket.runDir -eq 'run-B' } | Select-Object -First 1\n"
                    "$r = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket ([pscustomobject]@{ name = $B.name; path = $B.path; nonce = $B.ticket.nonce })\n"
                    "[pscustomobject]@{ state = $r.state; granted = [bool]$r.granted; reasons = @($r.staleTickets | ForEach-Object { $_.reason }); "
                    "left = @(Get-VenueTickets -Venue bachelor -ClaimDir $d | ForEach-Object { $_.ticket.runDir }) } | ConvertTo-Json -Compress")
        self.assertEqual((r["state"], r["granted"]), ("TAKEN", True), r)
        self.assertEqual(r["reasons"], ["dead-pid"], "the dead waiter's ticket is removed once, with its reason")
        self.assertEqual(r["left"], ["run-B"], "the stale ticket file must be gone")

    def test_b_a_silent_owner_ticket_goes_stale_after_its_heartbeat_window(self) -> None:
        r = self.ps("""
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -StaleAfterSec 90
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d -StaleAfterSec 90
$t0 = [DateTime]::UtcNow
$early = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B -TicketStaleAfterSec 90 -NowUtc $t0.AddSeconds(60).ToString('o')
$late = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B -TicketStaleAfterSec 90 -NowUtc $t0.AddSeconds(200).ToString('o')
[pscustomobject]@{ early = $early.state; earlyStale = @($early.staleTickets).Count; late = $late.state; lateGranted = [bool]$late.granted
  reasons = @($late.staleTickets | ForEach-Object { $_.reason }); aGone = -not (Test-Path -LiteralPath $A.path) } | ConvertTo-Json -Compress
""")
        self.assertEqual((r["early"], r["earlyStale"]), ("QUEUED", 0), "A's heartbeat is 60 s old of 90 s: still live")
        self.assertEqual((r["late"], r["lateGranted"], r["reasons"]), ("TAKEN", True, ["heartbeat"]))
        self.assertTrue(r["aGone"])

    def test_b_a_heartbeat_keeps_a_waiting_ticket_alive(self) -> None:
        r = self.ps("""
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -StaleAfterSec 90
$t0 = [DateTime]::UtcNow
$beat = Update-VenueTicket -Ticket $A -StaleAfterSec 90 -NowUtc $t0.AddSeconds(80).ToString('o')
$rows = @(Get-VenueTickets -Venue bachelor -ClaimDir $d -NowUtc $t0.AddSeconds(150).ToString('o'))
[pscustomobject]@{ beat = $beat; state = $rows[0].state; gone = (Update-VenueTicket -Ticket ([pscustomobject]@{ path = 'nope'; nonce = 'x' })) } | ConvertTo-Json -Compress
""")
        self.assertEqual((r["beat"], r["state"], r["gone"]), ("OK", "LIVE", "LOST"))

    # ---------------------------------------------------------------- (c) a release on GATE_BUSY keeps the place
    def test_c_a_release_on_gate_busy_keeps_the_ticket_ahead_of_the_waiter_behind(self) -> None:
        r = self.ps("""
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$a1 = Request-VenueClaim -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Ticket $A
$rel = Release-VenueClaim -Venue bachelor -Nonce $a1.claim.nonce -ClaimDir $d     # GATE_BUSY under claim: release, keep the ticket
$b1 = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B
$a2 = Request-VenueClaim -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Ticket $A
[pscustomobject]@{ a1 = $a1.state; rel = $rel; b1 = $b1.state; b1Pos = $b1.position; a2 = $a2.state; a2Granted = [bool]$a2.granted; sameTicket = ($a2.ticket.name -ceq $A.name); aPos = $a2.position } | ConvertTo-Json -Compress
""")
        self.assertEqual((r["a1"], r["rel"]), ("TAKEN", "RELEASED"))
        self.assertEqual((r["b1"], r["b1Pos"]), ("QUEUED", 2), "A released on GATE_BUSY and still holds the older ticket: B must not jump ahead")
        self.assertEqual((r["a2"], r["a2Granted"], r["sameTicket"], r["aPos"]), ("TAKEN", True, True, 1), "A got the claim again on its ORIGINAL ticket")

    def test_a_lost_ticket_is_retaken_at_the_back_of_the_line(self) -> None:
        r = self.ps(f"""
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
{_ps_remove_with_retry('$A.path')}
$a = Request-VenueClaim -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Ticket $A
[pscustomobject]@{{ state = $a.state; pos = $a.position; renamed = ($a.ticket.name -cne $A.name) }} | ConvertTo-Json -Compress
""")
        self.assertEqual((r["state"], r["pos"], r["renamed"]), ("QUEUED", 2, True))

    # ---------------------------------------------------------------- (d) back-compat with chains on the old code
    def test_d_a_legacy_ticketless_claimant_takes_a_free_claim_and_the_ticket_holder_proceeds_after_it(self) -> None:
        r = self.ps("""
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d
$legacy = Request-VenueClaim -Venue bachelor -RunDir 'run-L' -ClaimDir $d
$a1 = Request-VenueClaim -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Ticket $A
$rel = Release-VenueClaim -Venue bachelor -Nonce $legacy.claim.nonce -ClaimDir $d
$a2 = Request-VenueClaim -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Ticket $A
$plain = Request-VenueClaim -Venue bachelor -RunDir 'run-L2' -ClaimDir $d
[pscustomobject]@{ legacy = $legacy.state; legacyGranted = [bool]$legacy.granted; legacyTicket = ($null -eq $legacy.ticket); a1 = $a1.state; a1Pos = $a1.position; a1Holder = $a1.claim.runDir
  rel = $rel; a2 = $a2.state; a2Granted = [bool]$a2.granted; plain = $plain.state; plainHolder = $plain.claim.runDir } | ConvertTo-Json -Compress
""")
        self.assertEqual((r["legacy"], r["legacyGranted"], r["legacyTicket"]), ("TAKEN", True, True), "the ticketless call is the old one-shot attempt and takes a free claim")
        self.assertEqual((r["a1"], r["a1Pos"], r["a1Holder"]), ("LIVE", 1, "run-L"), "the ticket holder waits for the legacy claim, no more")
        self.assertEqual((r["rel"], r["a2"], r["a2Granted"]), ("RELEASED", "TAKEN", True), "and proceeds when the legacy chain releases")
        self.assertEqual((r["plain"], r["plainHolder"]), ("LIVE", "run-A"), "a legacy waiter is blocked by a live claim exactly as before")

    def test_d_the_claim_file_name_and_shape_are_unchanged(self) -> None:
        r = self.ps("$t = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d\n$c = Request-VenueClaim -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Ticket $t\n"
                    "[pscustomobject]@{ path = $c.path; keys = @((Get-Content -LiteralPath $c.path -Raw | ConvertFrom-Json).PSObject.Properties.Name) } | ConvertTo-Json -Compress")
        self.assertEqual(Path(r["path"]), self.claim_path)
        self.assertEqual(sorted(r["keys"]), sorted(["schema", "venue", "ownerPid", "ownerCreatedUtc", "host", "runDir", "purpose", "claimedUtc", "expiresUtc", "nonce"]))

    # ---------------------------------------------------------------- the line is visible
    def test_claim_status_lists_every_ticket_with_run_dir_pid_and_age(self) -> None:
        live = self.sleeper()
        self.ps(f"$A = New-VenueTicket -Venue bachelor -RunDir 'C:\\runs\\lane-A' -Purpose 'leg one' -ClaimDir $d -OwnerPid {live.pid}\nStart-Sleep -Milliseconds 30\n"
                f"$B = New-VenueTicket -Venue bachelor -RunDir 'C:\\runs\\lane-B' -ClaimDir $d -OwnerPid {live.pid}\n"
                f"$c = Request-VenueClaim -Venue bachelor -RunDir 'C:\\runs\\lane-A' -ClaimDir $d -Ticket $A -OwnerPid {live.pid}\n'{{}}'")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(RUNNER), "-ClaimStatus", "-Venue", "bachelor", "-ClaimDir", str(self.claims)],
                           capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        lines = r.stdout.splitlines()
        self.assertTrue(any(l.startswith("CLAIM_STATUS venue=bachelor state=LIVE") and "runDir=C:\\runs\\lane-A" in l and "holderPid=" in l and "ageSec=" in l for l in lines), lines)
        self.assertIn("TICKET_QUEUE venue=bachelor live=2 stale=0", lines)
        tickets = [l for l in lines if l.startswith("TICKET position=")]
        self.assertEqual(len(tickets), 2, lines)
        for want, line in zip(("lane-A", "lane-B"), tickets):
            self.assertIn(f"runDir=C:\\runs\\{want}", line)
            self.assertRegex(line, r"pid=\d+ .*ageSec=\d+ heartbeatAgeSec=\d+")
        self.assertTrue(tickets[0].startswith("TICKET position=1 ") and tickets[1].startswith("TICKET position=2 "), tickets)

    # ---------------------------------------------------------------- the chain uses it
    def test_chains_are_served_in_arrival_order_not_in_poll_order(self) -> None:
        rd_x, rd_a, rd_b = self.case / "lane-X", self.case / "lane-A", self.case / "lane-B"
        px = self.start_chain(rd_x, self.specs[2], claim_poll=1, FAKE_LEG_SLEEP="16")
        self.wait_for(lambda: self.claim_path.exists() and self.leg_starts() == ["fx-c.json"], "X holding the claim and running its leg")
        pa = self.start_chain(rd_a, self.specs[0], claim_poll=6)    # arrives first, polls its turn every 5-6 s
        self.wait_for(lambda: self.log_has(rd_a, "CLAIM_HELD"), "A waiting")
        pb = self.start_chain(rd_b, self.specs[1], claim_poll=1)    # arrives second, polls every second
        self.wait_for(lambda: self.log_has(rd_b, "CLAIM_HELD"), "B waiting")
        outs = [self.finish(p, 240) for p in (px, pa, pb)]
        self.assertEqual([p.returncode for p in (px, pa, pb)], [0, 0, 0], "\n----\n".join(outs))
        self.assertEqual(self.leg_starts(), ["fx-c.json", "fx-a.json", "fx-b.json"], "B, the later arrival, polled faster and took the claim first: no FIFO")
        self.assertTrue(any("queue=[#1" in l and "#2" in l for l in self.chain_log(rd_b)), self.chain_log(rd_b))
        self.assertFalse(self.claim_path.exists(), "a claim was left behind")
        self.assertEqual(list(self.ticket_dir.glob("*.ticket.json")), [], "a ticket was left behind")

    def test_a_gate_busy_under_claim_keeps_the_ticket_and_the_leg_still_runs(self) -> None:
        rd = self.case / "lane-K"
        p = subprocess.run(self.chain_args(rd, self.specs[0]), capture_output=True, text=True, timeout=240, env=self.env(FAKE_QUIET_MODES="QUIET,BUSY,QUIET,QUIET"))
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        log = self.chain_log(rd)
        taken = [l for l in log if " TICKET_TAKEN " in l]
        self.assertEqual(len(taken), 1, "the ticket must be taken once and kept across the GATE_BUSY release: " + "\n".join(log))
        name = taken[0].split("ticket=")[1].split()[0]
        kept = [l for l in log if " TICKET_KEPT " in l]
        self.assertEqual(len(kept), 1, log)
        self.assertIn(f"ticket={name}", kept[0])
        ended = [l for l in log if " TICKET_ENDED " in l]
        self.assertEqual(len(ended), 1, log)
        self.assertIn(f"ticket={name} result=REMOVED reason=leg-starting", ended[0])
        self.assertEqual(len([l for l in log if " CLAIM_RELEASED " in l]), 2, "released on GATE_BUSY, then again after the leg")
        self.assertEqual(base.chain_result(p.stdout)["legs"][0]["status"], "RAN")

    def test_a_chain_that_is_not_quiet_after_its_one_kept_probe_gives_its_place_up(self) -> None:
        rd = self.case / "lane-D"
        p = subprocess.run(self.chain_args(rd, self.specs[0]), capture_output=True, text=True, timeout=240, env=self.env(FAKE_QUIET_MODES="QUIET,BUSY,BUSY,QUIET,QUIET"))
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        log = self.chain_log(rd)
        self.assertEqual(len([l for l in log if " TICKET_TAKEN " in l]), 2, "after the second GATE_BUSY the place is given up and a new ticket taken: " + "\n".join(log))
        self.assertEqual(len([l for l in log if " TICKET_DROPPED " in l and "reason=not-quiet-after-one-probe" in l]), 1, log)
        self.assertEqual(list(self.ticket_dir.glob("*.ticket.json")), [])

    def test_a_dead_waiters_ticket_is_removed_by_the_next_chain_and_logged(self) -> None:
        dead = self.sleeper()
        self.ps(f"$A = New-VenueTicket -Venue bachelor -RunDir 'run-dead' -ClaimDir $d -OwnerPid {dead.pid}\n'{{}}'")
        dead.kill(); dead.wait()
        rd = self.case / "lane-S"
        p = subprocess.run(self.chain_args(rd, self.specs[0]), capture_output=True, text=True, timeout=240, env=self.env())
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        removed = [l for l in self.chain_log(rd) if " TICKET_STALE_REMOVED " in l]
        self.assertEqual(len(removed), 1, removed)
        self.assertIn(f"reason=dead-pid ownerPid={dead.pid} runDir=run-dead", removed[0])
        self.assertEqual(base.chain_result(p.stdout)["legs"][0]["status"], "RAN")
        self.assertEqual(list(self.ticket_dir.glob("*.ticket.json")), [])

    def test_a_chain_never_waits_on_a_legacy_claim_longer_than_its_owner_holds_it(self) -> None:
        """A legacy (old code) chain holds the claim; a ticketed chain waits behind it, then runs. Nothing ticketless is ever in the line to wait on."""
        started = datetime.now(timezone.utc)
        legacy = self.sleeper()
        self.claims.mkdir(parents=True, exist_ok=True)
        start_iso = base.pwsh_text(f"(Get-Process -Id {legacy.pid}).StartTime.ToUniversalTime().ToString('o')")
        self.claim_path.write_text(json.dumps({
            "schema": "mlv-app/venue-claim/v1", "venue": "bachelor", "ownerPid": legacy.pid, "ownerCreatedUtc": start_iso, "host": "H", "runDir": "legacy-chain", "purpose": "old code",
            "claimedUtc": utc_iso(started), "expiresUtc": utc_iso(started + timedelta(hours=3)), "nonce": "legacy"}) + "\n", encoding="utf-8")
        rd = self.case / "lane-T"
        p = self.start_chain(rd, self.specs[0], claim_poll=1)
        self.wait_for(lambda: self.log_has(rd, "CLAIM_HELD"), "the ticketed chain waiting on the legacy claim")
        self.assertEqual(self.leg_starts(), [], "the legacy claim is live: no leg may start")
        self.claim_path.unlink()   # the legacy chain releases
        out = self.finish(p, 120)
        self.assertEqual(p.returncode, 0, out)
        self.assertEqual(self.leg_starts(), ["fx-a.json"])

    # ---------------------------------------------------------------- r2: a kept place is bounded, a probe window is derived, equal ticks have a tie-break
    def mutant_runner(self, old: str, new: str) -> Path:
        """A copy of the runner + module in a scratch dir with ONE source line replaced (the replaced text must occur exactly once)."""
        d = Path(tempfile.mkdtemp(prefix="mut-", dir=self.case))
        text = RUNNER.read_text(encoding="utf-8")
        self.assertEqual(text.count(old), 1, f"mutation anchor moved: {old}")
        copy_with_siblings(RUNNER, d)   # VENUE-CHAIN-PLAN-PREFLIGHT-PARITY-1: the runner's own siblings (VenueLegSpecPreflight.psm1, DualVenueRunner.psm1), then the mutated text over the copy
        (d / RUNNER.name).write_text(text.replace(old, new), encoding="utf-8")
        return d / RUNNER.name

    def run_kept_head_scenario(self, runner: Path | None) -> tuple[list[str], list[str], list[str]]:
        """X holds the claim; A (head, QUIET/BUSY/QUIET/BUSY/QUIET probes) and a ready follower B queue behind it. Returns (leg starts, A's log, B's log)."""
        rd_x, rd_a, rd_b = self.case / "lane-X", self.case / "lane-A", self.case / "lane-B"
        px = self.start_chain(rd_x, self.specs[2], claim_poll=1, runner=runner, deadline_sec=300, FAKE_LEG_SLEEP="12")
        self.wait_for(lambda: self.claim_path.exists() and self.leg_starts() == ["fx-c.json"], "X holding the claim and running its leg")
        pa = self.start_chain(rd_a, self.specs[0], claim_poll=1, runner=runner, deadline_sec=300, FAKE_QUIET_MODES="QUIET,BUSY,QUIET,BUSY,QUIET")
        self.wait_for(lambda: self.log_has(rd_a, "CLAIM_HELD"), "A (the head) waiting")
        pb = self.start_chain(rd_b, self.specs[1], claim_poll=1, runner=runner, deadline_sec=300)
        self.wait_for(lambda: self.log_has(rd_b, "CLAIM_HELD"), "B (the follower) waiting behind A")
        try:
            outs = [self.finish(p, 240) for p in (px, pa, pb)]
        except subprocess.TimeoutExpired:
            logs = {rd.name: (rd / "chain.log").read_text(encoding="utf-8") if (rd / "chain.log").exists() else "(no chain.log)" for rd in (rd_x, rd_a, rd_b)}
            tickets = sorted(f.name for f in self.ticket_dir.glob("*.ticket.json")) if self.ticket_dir.exists() else []
            self.fail("a chain did not finish in 240 s\n" + "\n----\n".join(f"{k}:\n{v}" for k, v in logs.items()) + f"\nclaim exists={self.claim_path.exists()} tickets={tickets} legs={self.leg_starts()}")
        self.assertEqual([p.returncode for p in (px, pa, pb)], [0, 0, 0], "\n----\n".join(outs))
        return self.leg_starts(), self.chain_log(rd_a), self.chain_log(rd_b)

    def test_r2_b1_a_head_that_keeps_failing_under_the_claim_loses_its_place_to_a_ready_follower(self) -> None:
        starts, log_a, log_b = self.run_kept_head_scenario(None)
        kept = [l for l in log_a if " TICKET_KEPT " in l]
        dropped = [l for l in log_a if " TICKET_DROPPED " in l]
        self.assertEqual(len(kept), 1, "the ONE allowed keep: " + "\n".join(log_a))
        self.assertIn("keeps=1/1", kept[0])
        self.assertEqual(len(dropped), 1, "the next GATE_BUSY under the claim gives the place up: " + "\n".join(log_a))
        self.assertIn("reason=gate-busy-under-claim-after-kept-cycles keeps=1/1", dropped[0])
        self.assertEqual(starts, ["fx-c.json", "fx-b.json", "fx-a.json"], "the ready follower B must take the claim once A has used its one keep: " + "\n".join(log_b))
        self.assertEqual(len([l for l in log_a if " TICKET_TAKEN " in l]), 2, "A rejoins with a new ticket at the back: " + "\n".join(log_a))

    def test_r2_b1_mutation_without_the_keep_counter_the_head_keeps_its_place_forever(self) -> None:
        mut = self.mutant_runner("if ($ticketKeeps -lt $TicketKeepMax) {", "if ($true) {")
        starts, log_a, _ = self.run_kept_head_scenario(mut)
        self.assertEqual(len([l for l in log_a if " TICKET_DROPPED " in l]), 0, "the mutant must never drop: " + "\n".join(log_a))
        self.assertEqual(starts, ["fx-c.json", "fx-a.json", "fx-b.json"], "the mutant reproduces the starvation: A runs ahead of the ready follower B")

    PROBE_DUMP_FAKE = base.FAKE_QUIET.replace(
        "$held = $false",
        "if ($env:FAKE_TICKET_DUMP) { $tk = Join-Path (Split-Path -Parent $env:FAKE_CLAIM_PATH) 'bachelor.tickets'; foreach ($f in @(Get-ChildItem -LiteralPath $tk -Filter '*.ticket.json' -ErrorAction SilentlyContinue)) { "
        "Add-Content -LiteralPath $env:FAKE_TICKET_DUMP -Value ('{0} {1} {2}' -f $MaxWaitSec, $MaxAdmissionWaitSec, ([IO.File]::ReadAllText($f.FullName).Trim())) } }\n$held = $false", 1)

    def probe_phase_ticket(self, runner: Path | None = None, extra: tuple[str, ...] = ()) -> tuple[int, dict]:
        """Run one chain whose first under-claim probe is GATE_BUSY (the ticket is kept) and whose second PRE-CLAIM probe is the kept head's probe: returns the
        admission bound the chain passed to that probe and the ticket file as it stood while the probe ran."""
        fake = self.case / "fake-quiet-dump.ps1"
        fake.write_text(self.PROBE_DUMP_FAKE, encoding="utf-8")
        dump = self.case / "ticket-dump.log"
        rd = self.case / "lane-P"
        p = subprocess.run(self.chain_args(rd, self.specs[0], runner=runner, quiet=fake, extra=extra), capture_output=True, text=True, timeout=240,
                           env=self.env(FAKE_QUIET_MODES="QUIET,BUSY,QUIET,QUIET", FAKE_TICKET_DUMP=str(dump)))
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        rows = [l.split(" ", 2) for l in dump.read_text(encoding="utf-8").splitlines()]
        pre_claim = [r for r in rows if r[0] == "600"]   # the kept head's pre-claim probe runs with -MaxWaitSec 600 (QuietMaxWaitSec); the under-claim probe runs with 0
        self.assertEqual(len(pre_claim), 1, rows)
        return int(pre_claim[0][1]), json.loads(pre_claim[0][2])

    def staleness_scenario(self, stale_after_sec: int, heartbeat_age_sec: int) -> dict:
        """A head ticket with the given staleAfterSec whose owner is live (a real process, its true start time) and one whose owner is dead, judged heartbeat_age_sec
        after their last heartbeat."""
        live, dead = self.sleeper(), self.sleeper()
        self.ps(f"$L = New-VenueTicket -Venue bachelor -RunDir 'run-live' -ClaimDir $d -OwnerPid {live.pid} -StaleAfterSec {stale_after_sec}\n"
                f"Start-Sleep -Milliseconds 30\n$D = New-VenueTicket -Venue bachelor -RunDir 'run-dead' -ClaimDir $d -OwnerPid {dead.pid} -StaleAfterSec {stale_after_sec}\n'{{}}'")
        dead.kill(); dead.wait()
        return self.ps(f"$rows = @(Get-VenueTickets -Venue bachelor -ClaimDir $d -NowUtc ([DateTime]::UtcNow.AddSeconds({heartbeat_age_sec})).ToString('o'))\n"
                       "[pscustomobject]@{ rows = @($rows | ForEach-Object { [pscustomobject]@{ run = $_.ticket.runDir; state = $_.state; reason = $_.reason } }) } | ConvertTo-Json -Compress -Depth 4")

    def test_r2_b2_a_live_head_in_a_long_probe_is_not_stale_at_700_s_but_a_dead_one_is_at_once(self) -> None:
        admission, ticket = self.probe_phase_ticket()
        self.assertEqual(admission, 7200, "the chain must pass the probe an explicit admission bound")
        self.assertEqual(ticket["phase"], "probing")
        self.assertEqual(ticket["staleAfterSec"], 600 + 300 + 7200 + 120 + 120 + 10,
                         "the window is derived from QuietMaxWaitSec + um-run's waits + the admission bound + a margin (max(10, 3 x ClaimPollSec 1))")
        r = self.staleness_scenario(int(ticket["staleAfterSec"]), heartbeat_age_sec=700)
        by_run = {row["run"]: row for row in r["rows"]}
        self.assertEqual((by_run["run-live"]["state"], by_run["run-live"]["reason"]), ("LIVE", None), "a live head whose probe is still pending 700 s in must keep its place")
        self.assertEqual((by_run["run-dead"]["state"], by_run["run-dead"]["reason"]), ("STALE", "dead-pid"), "a dead owner is stale at once whatever the window")

    def test_r2_b2_a_tighter_admission_bound_gives_a_proportionally_shorter_window(self) -> None:
        admission, ticket = self.probe_phase_ticket(extra=("-ProbeAdmissionWaitSec", "100", "-QuietMaxWaitSec", "600"))
        self.assertEqual(admission, 100)
        self.assertEqual(ticket["staleAfterSec"], 600 + 300 + 100 + 120 + 120 + 10)

    def test_r2_b2_mutation_with_the_old_derivation_a_live_head_goes_stale_at_700_s(self) -> None:
        mut = self.mutant_runner("$ticketProbeStaleSec = Get-VenueTicketProbeStaleSec -QuietMaxWaitSec $QuietMaxWaitSec -AdmissionWaitSec $ProbeAdmissionWaitSec -MarginSec $ticketPollStaleSec",
                                 "$ticketProbeStaleSec = $QuietMaxWaitSec + $ticketPollStaleSec")
        _, ticket = self.probe_phase_ticket(runner=mut)
        r = self.staleness_scenario(int(ticket["staleAfterSec"]), heartbeat_age_sec=700)
        live = [row for row in r["rows"] if row["run"] == "run-live"][0]
        self.assertEqual((live["state"], live["reason"]), ("STALE", "heartbeat"), "the mutant reproduces sol B2: the live head is removed as heartbeat-stale")

    TIE_BREAK = """
$dir = Get-VenueTicketDir -Venue bachelor -ClaimDir $d
New-Item -ItemType Directory -Force -Path $dir | Out-Null
foreach ($n in @@NAMES@@) { Set-Content -LiteralPath (Join-Path $dir $n) -Value '{}' }
[pscustomobject]@{ order = @(Get-VenueTickets -Venue bachelor -ClaimDir $d | ForEach-Object { $_.name }) } | ConvertTo-Json -Compress
"""

    def tie_break_order(self, names: list[str], module: Path | None = None) -> list[str]:
        """The line's order for ticket files created in the order given (each unparseable and fresh, so it counts as live 'being-written')."""
        return self.ps(self.TIE_BREAK.replace("@@NAMES@@", "@(" + ",".join(f"'{n}'" for n in names) + ")"), module=module)["order"]

    def test_r2_equal_tick_tickets_order_by_pid_then_start_not_by_enumeration(self) -> None:
        tick = "0000000000000000100"
        # string order of the names is NOT numeric order: p10 < p9 and 40 < 5 as text
        want = [f"{tick}-p9-5.ticket.json", f"{tick}-p9-40.ticket.json", f"{tick}-p10-5.ticket.json", f"{tick}-p10-40.ticket.json", f"0000000000000000101-p1-1.ticket.json"]
        self.assertEqual(self.tie_break_order(list(reversed(want))), want, "equal ticks order by pid then start ticks as NUMBERS, whatever order the files were created in")

    def test_r2_mutation_without_the_tie_break_equal_ticks_follow_enumeration_order(self) -> None:
        text = MODULE.read_text(encoding="utf-8")
        anchor = "Sort-Object -Property key, pidKey, startKey, name"
        self.assertEqual(text.count(anchor), 1, "mutation anchor moved")
        mut = copy_with_siblings(MODULE, Path(tempfile.mkdtemp(prefix="mut-", dir=self.case)), text.replace(anchor, "Sort-Object -Property key"))
        tick = "0000000000000000100"
        got = self.tie_break_order([f"{tick}-p9-5.ticket.json", f"{tick}-p10-5.ticket.json"], module=mut)
        self.assertEqual(got, [f"{tick}-p10-5.ticket.json", f"{tick}-p9-5.ticket.json"], "the mutant orders by file name text: p10 before p9")

    # ---------------------------------------------------------------- r3: the chain's argument list is bound against the REAL probe (hub-found blocker, PR #416)
    # r2 passed the chain's -MaxAdmissionWaitSec only to the FAKE probe, which declares it; the real Wait-VenueQuiet.ps1 did not, so pwsh failed parameter binding and
    # every quiet probe launched through the chain was VENUE_QUIET_UNKNOWN (r8v on Bachelor, "FIFO DEFECT"). Nothing compared the two sides; these tests do.
    AST_PRELUDE = r"""
$ErrorActionPreference = 'Stop'
function Get-Ast([string]$Path) {
    $t = $null; $e = $null
    $a = [System.Management.Automation.Language.Parser]::ParseFile($Path, [ref]$t, [ref]$e)
    if ($e.Count) { throw "parse errors in ${Path}: $($e[0].Message)" }
    $a
}
function Get-ParamNames($Ast, [string]$Set) {
    # the parameters bound in parameter set $Set: those with no ParameterSetName at all (every set) and those naming it ('*' = every declared parameter)
    $names = @()
    foreach ($p in $Ast.ParamBlock.Parameters) {
        $sets = @()
        foreach ($attr in $p.Attributes) {
            if ($attr -is [System.Management.Automation.Language.AttributeAst] -and $attr.TypeName.Name -ceq 'Parameter') {
                foreach ($na in $attr.NamedArguments) { if ($na.ArgumentName -ceq 'ParameterSetName') { $sets += [string]$na.Argument.Value } }
            }
        }
        if ($Set -ceq '*' -or $sets.Count -eq 0 -or $sets -contains $Set) { $names += $p.Name.VariablePath.UserPath }
    }
    $names
}
"""
    CHAIN_ARGS_PS = r"param([string]$Runner, [string]$Quiet)" + AST_PRELUDE + r"""
$r = Get-Ast $Runner
$fn = $r.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Invoke-QuietProbe' }, $true)
if ($null -eq $fn) { throw 'Invoke-QuietProbe not found' }
$asg = $fn.Body.Find({ param($n) $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and $n.Left.Extent.Text -ceq '$qArgs' }, $true)
if ($null -eq $asg) { throw '$qArgs assignment not found' }
$consts = @($asg.Right.FindAll({ param($n) $n -is [System.Management.Automation.Language.StringConstantExpressionAst] }, $true) | Sort-Object { $_.Extent.StartOffset } | ForEach-Object { [string]$_.Value })
$i = [array]::IndexOf($consts, '-File')
if ($i -lt 0) { throw '-File not found in $qArgs' }
$passed = @($consts[($i + 1)..($consts.Count - 1)] | Where-Object { $_ -cmatch '^-[A-Za-z]' })
$live = @(Get-ParamNames (Get-Ast $Quiet) 'Live')
[ordered]@{ passed = $passed; live = $live; missing = @($passed | Where-Object { $live -notcontains $_.TrimStart('-') }) } | ConvertTo-Json -Compress
"""
    UMRUN_CALL_PS = r"param([string]$Quiet, [string]$UmRun)" + AST_PRELUDE + r"""
$q = Get-Ast $Quiet
$calls = @($q.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] -and $n.InvocationOperator -eq 'Ampersand' -and $n.CommandElements[0] -is [System.Management.Automation.Language.VariableExpressionAst] -and $n.CommandElements[0].VariablePath.UserPath -ceq 'umRun' }, $true))
if ($calls.Count -ne 1) { throw "expected exactly one & `$umRun call, found $($calls.Count)" }
$els = @($calls[0].CommandElements)
$pairs = @()
for ($k = 1; $k -lt $els.Count; $k++) {
    if ($els[$k] -is [System.Management.Automation.Language.CommandParameterAst]) {
        $v = $(if ($null -ne $els[$k].Argument) { $els[$k].Argument.Extent.Text } elseif ($k + 1 -lt $els.Count -and $els[$k + 1] -isnot [System.Management.Automation.Language.CommandParameterAst]) { $els[$k + 1].Extent.Text } else { '' })
        $pairs += "$($els[$k].ParameterName)=$v"
    }
}
$declared = @(Get-ParamNames (Get-Ast $UmRun) '*')
[ordered]@{ pairs = $pairs; declared = $declared; missing = @($pairs | ForEach-Object { ($_ -split '=')[0] } | Where-Object { $declared -notcontains $_ }) } | ConvertTo-Json -Compress
"""

    def ast_json(self, script: str, *args: str) -> dict:
        f = self.case / f"ast-{len(list(self.case.glob('ast-*.ps1')))}.ps1"
        f.write_text(script, encoding="utf-8")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(f), *args], capture_output=True, text=True, timeout=120)
        if r.returncode != 0:
            raise AssertionError(f"AST scenario failed ({r.returncode}):\n{r.stdout}\n{r.stderr}")
        return json.loads([l for l in r.stdout.splitlines() if l.strip()][-1])

    def mutant_copy(self, src: Path, old: str, new: str) -> Path:
        text = src.read_text(encoding="utf-8")
        self.assertEqual(text.count(old), 1, f"mutation anchor moved in {src.name}")
        out = self.case / f"mutant-{src.name}"
        out.write_text(text.replace(old, new), encoding="utf-8")
        return out

    def test_r3_every_argument_the_chain_passes_the_probe_is_a_declared_live_parameter(self) -> None:
        r = self.ast_json(self.CHAIN_ARGS_PS, str(RUNNER), str(QUIET))
        self.assertIn("-MaxAdmissionWaitSec", r["passed"], "the AST walk must see the admission bound the chain passes (else this guard is blind)")
        self.assertIn("-Venue", r["passed"])
        self.assertGreaterEqual(len(r["passed"]), 7)
        self.assertEqual(r["missing"], [], "the chain passes parameters Wait-VenueQuiet.ps1 does not declare in its Live set: pwsh fails binding and every probe is NOT_RUN")

    def test_r3_mutation_a_probe_without_the_admission_parameter_is_caught(self) -> None:
        mut = self.mutant_copy(QUIET, "    [Parameter(ParameterSetName = 'Live')][ValidateRange(1, 86400)][int]$MaxAdmissionWaitSec = 7200,\n", "")
        r = self.ast_json(self.CHAIN_ARGS_PS, str(RUNNER), str(mut))
        self.assertEqual(r["missing"], ["-MaxAdmissionWaitSec"], "the r2 state: the chain passes a parameter the probe lacks")

    def test_r3_mutation_a_chain_that_passes_an_unknown_parameter_is_caught(self) -> None:
        mut = self.mutant_copy(RUNNER, "'-MaxAdmissionWaitSec', [string]$ProbeAdmissionWaitSec)", "'-MaxAdmissionWaitSec', [string]$ProbeAdmissionWaitSec, '-NoSuchProbeParameter', '1')")
        r = self.ast_json(self.CHAIN_ARGS_PS, str(mut), str(QUIET))
        self.assertEqual(r["missing"], ["-NoSuchProbeParameter"])

    def test_r3_the_probe_forwards_its_admission_bound_to_um_run(self) -> None:
        # BENCH-THERMAL-GATE-CPU-UNPACED-LEGS-1 r9 (adversary-c270ccf0.json A1): the bound reaches um-run through Get-UmRunProbeWaits, which passes it unchanged without a hard cutoff and
        # cuts it (never raises it) with one; the forward is the call's $umWaits.MaxAdmissionWaitSec built from the probe's own $MaxAdmissionWaitSec
        r = self.ast_json(self.UMRUN_CALL_PS, str(QUIET), str(UM_RUN))
        self.assertIn("MaxAdmissionWaitSec=$umWaits.MaxAdmissionWaitSec", r["pairs"], "the um-run call must pass the probe's own -MaxAdmissionWaitSec through (um-run's default is 7200 s)")
        self.assertRegex(QUIET.read_text(encoding="utf-8"), r"\$umWaits = Get-UmRunProbeWaits .*\) \$MaxAdmissionWaitSec\n", "the waits are built from the probe's own -MaxAdmissionWaitSec")
        self.assertIn("MaxAdmissionWaitSec", r["declared"])
        self.assertEqual(r["missing"], [], "the um-run call passes a parameter um-run.ps1 does not declare")

    def test_r3_mutation_a_probe_that_does_not_forward_the_bound_is_caught(self) -> None:
        # r7: the call also carries @umNotAfter (the hard cutoff as the job's -NotAfterUtc; adversary-8e715b8d.json A1), after the forwarded bound
        # r9 (adversary-c270ccf0.json A1): the forwarded bound is the cut one, $umWaits.MaxAdmissionWaitSec
        call = "-MaxClaimedWaitSec $umWaits.MaxClaimedWaitSec -MaxAdmissionWaitSec $umWaits.MaxAdmissionWaitSec @umNotAfter 6>$null)"
        for new in ("-MaxClaimedWaitSec $umWaits.MaxClaimedWaitSec @umNotAfter 6>$null)", "-MaxClaimedWaitSec $umWaits.MaxClaimedWaitSec -MaxAdmissionWaitSec 7200 @umNotAfter 6>$null)"):
            mut = self.mutant_copy(QUIET, call, new)
            r = self.ast_json(self.UMRUN_CALL_PS, str(mut), str(UM_RUN))
            self.assertNotIn("MaxAdmissionWaitSec=$umWaits.MaxAdmissionWaitSec", r["pairs"], f"mutant {new!r} must not look like a forward")

    def run_real_probe(self, *extra: str) -> subprocess.CompletedProcess:
        """The REAL Wait-VenueQuiet.ps1, Live set, against a share that does not exist: it stops at GATE_UNREADABLE (exit 4) before any probe job is written or
        submitted, so no venue, no claim and no um-run is involved. WorkDir and share are scratch paths under the test's temp dir."""
        share = self.case / "no-such-agent-share"
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(QUIET), "-Venue", "bachelor", "-WorkDir", str(self.case / "quiet-work"),
                            "-AgentShare", str(share), "-AllowShareOverride", "-MaxWaitSec", "5", "-MaxGateSec", "5", "-ReadAttempts", "1", "-ReadBackoffSec", "0", *extra],
                           capture_output=True, text=True, timeout=120)
        self.assertFalse(share.exists(), "the probe must not create the share")
        return r

    def test_r3_the_real_probe_binds_the_admission_parameter_the_chain_passes(self) -> None:
        r = self.run_real_probe("-ThresholdPercent", "20", "-RecheckSec", "90", "-MaxAdmissionWaitSec", "7200")
        text = r.stdout + r.stderr
        self.assertNotIn("parameter cannot be found", text, text)
        self.assertNotIn("Cannot validate argument", text, text)
        self.assertEqual(r.returncode, 4, text)
        self.assertIn("GATE_UNREADABLE", text)

    def test_r3_the_real_probe_validates_the_admission_range_so_the_binding_is_the_declared_one(self) -> None:
        for bad in ("0", "86401"):
            r = self.run_real_probe("-MaxAdmissionWaitSec", bad)
            text = r.stdout + r.stderr
            self.assertNotEqual(r.returncode, 4, text)
            self.assertIn("Cannot validate argument on parameter 'MaxAdmissionWaitSec'", text)

    # ---------------------------------------------------------------- LEASE-BATCH-IDLE-END-UNSEEN-1 r6 (Grok G10 on #817; adversary-848f6559.json A3): -WaitUntilUtc, run for real
    # The real Wait-VenueQuiet.ps1, Live set, against a scratch share whose inbox holds one queued job: the queue gate stays BUSY, so the script never submits a probe (no um-run,
    # no venue). DST wrapper: the same script run in a process whose local zone is the host's own offset shifted by an hour, which is what a DST fall-back (or spring-forward)
    # between the cutoff instant and now does to a cutoff read as LocalDateTime. The host clock is never touched.
    DST_WRAPPER = r"""
param([string]$Quiet, [string]$ParamsJson, [double]$ShiftHours, [string]$WaitUntilUtc)
$cd = [TimeZoneInfo].GetField('s_cachedData', [Reflection.BindingFlags]'NonPublic,Static').GetValue($null)
$os = [DateTimeOffset]::Now.Offset
$z = [TimeZoneInfo]::CreateCustomTimeZone('test-shifted', $os.Add([TimeSpan]::FromHours($ShiftHours)), 'test-shifted', 'test-shifted')
$cd.GetType().GetField('_localTimeZone', [Reflection.BindingFlags]'NonPublic,Instance').SetValue($cd, $z)
if ([TimeZoneInfo]::Local.BaseUtcOffset -ne $os.Add([TimeSpan]::FromHours($ShiftHours))) { [Console]::Error.WriteLine('WRAPPER could not shift the local zone'); exit 99 }
$h = @{}; foreach ($p in (ConvertFrom-Json $ParamsJson).PSObject.Properties) { $h[$p.Name] = $p.Value }
$h['WaitUntilUtc'] = $WaitUntilUtc   # passed as its own string: ConvertFrom-Json turns an ISO string into a DateTime
& $Quiet @h
exit $LASTEXITCODE
"""

    def busy_share(self) -> Path:
        share = self.case / "busy-share"
        (share / "inbox").mkdir(parents=True)
        (share / "running").mkdir()
        (share / "inbox" / "someone-else.job.ps1").write_text("# queued by another lane\n", encoding="utf-8")
        return share

    def run_real_gate(self, share: Path, until: str, max_sec: int = 30, shift_hours: float | None = None) -> tuple[subprocess.CompletedProcess, float]:
        params = {"Venue": "bachelor", "WorkDir": str(self.case / "quiet-work"), "AgentShare": str(share), "AllowShareOverride": True, "MaxWaitSec": max_sec,
                  "MaxGateSec": max_sec, "GatePollSec": 1, "ReadAttempts": 1, "ReadBackoffSec": 0, "WaitUntilUtc": until}
        if shift_hours is None:
            argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(QUIET)]
            for k, v in params.items():
                argv += [f"-{k}"] if v is True else [f"-{k}", str(v)]
        else:
            wrapper = self.case / "dst-wrapper.ps1"
            wrapper.write_text(self.DST_WRAPPER, encoding="utf-8")
            rest = {k: v for k, v in params.items() if k != "WaitUntilUtc"}
            argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(wrapper), "-Quiet", str(QUIET), "-ParamsJson", json.dumps(rest), "-ShiftHours", str(shift_hours),
                    "-WaitUntilUtc", until]
        t = time.monotonic()
        r = subprocess.run(argv, capture_output=True, text=True, timeout=180)
        return r, time.monotonic() - t

    def assert_nothing_dispatched(self, share: Path) -> None:
        self.assertEqual(sorted(p.name for p in (share / "inbox").iterdir()), ["someone-else.job.ps1"], "the probe submitted a job")
        self.assertEqual(list((share / "running").iterdir()), [])
        self.assertFalse((share / "outbox").exists())

    @staticmethod
    def waited(text: str) -> int:
        import re
        m = re.search(r"^GATE_BUSY \S+ waitedSec=(\d+)$", text, re.M)
        assert m, text
        return int(m.group(1))

    def test_r6_g10_a_busy_queue_gate_ends_at_wait_until_utc_not_at_max_wait(self) -> None:
        # Grok G10 (a): -MaxWaitSec 30 -MaxGateSec 30 and a cutoff 2 s out: GATE_BUSY (exit 3) after about 2 s, nothing dispatched. Both ISO spellings the runner and a
        # person write (the 'o' round-trip form with 7 fractional digits, and seconds with Z) are read.
        share = self.busy_share()
        for name, fmt in (("round-trip", lambda d: d.strftime("%Y-%m-%dT%H:%M:%S.%f") + "0Z"), ("seconds", lambda d: d.strftime("%Y-%m-%dT%H:%M:%SZ"))):
            with self.subTest(form=name):
                until = fmt(datetime.now(timezone.utc) + timedelta(seconds=3 if name == "seconds" else 2))
                r, took = self.run_real_gate(share, until)
                text = r.stdout + r.stderr
                self.assertEqual(r.returncode, 3, text)
                self.assertLessEqual(self.waited(text), 3, text)
                self.assertLess(took, 20, f"the gate ran {took:.1f} s past a cutoff about 2 s out: {text}")
                self.assert_nothing_dispatched(share)

    def test_r6_g10_a_wait_until_utc_that_is_not_an_iso_instant_is_refused_before_anything_is_read(self) -> None:
        # Grok G10 (b)/(c): 'nope', and forms [DateTimeOffset]::TryParse with InvariantCulture accepted although the USAGE text says "is not an ISO 8601 instant" (11/14/2026, a
        # long date): exit 2, the USAGE line, no gate line, nothing dispatched.
        share = self.busy_share()
        for bad in ("nope", "11/14/2026", "11/14/2026 18:00:00", "Saturday, November 14, 2026", "2026-11-14"):
            with self.subTest(value=bad):
                r, _ = self.run_real_gate(share, bad)
                text = r.stdout + r.stderr
                self.assertEqual(r.returncode, 2, text)
                self.assertIn(f"USAGE -WaitUntilUtc '{bad}' is not an ISO 8601 instant", text)
                self.assertNotIn("GATE ", text)
                self.assert_nothing_dispatched(share)

    def test_r6_adv_a3_the_cutoff_holds_when_the_local_offset_moved_between_it_and_now(self) -> None:
        # adversary-848f6559.json A3: the clamp read the cutoff as LocalDateTime and compared it with local Get-Date values, which compare by ticks only. When the cutoff's local
        # offset differs from now's (a DST fall-back between them), an EXPIRED cutoff read an hour late and the gate waited its whole -MaxWaitSec past it; a cutoff a few seconds out
        # read an hour early and the gate gave up at once (a false GATE_BUSY). Every clock in the script is UTC now.
        share = self.busy_share()
        r, took = self.run_real_gate(share, utc_iso(datetime.now(timezone.utc) - timedelta(seconds=5)), max_sec=10, shift_hours=1)
        text = r.stdout + r.stderr
        self.assertNotEqual(r.returncode, 99, text)
        self.assertEqual(r.returncode, 3, text)
        self.assertLessEqual(self.waited(text), 1, f"an expired cutoff (read an hour late) did not end the gate: {text}")
        self.assert_nothing_dispatched(share)
        r, took = self.run_real_gate(share, utc_iso(datetime.now(timezone.utc) + timedelta(seconds=5)), max_sec=20, shift_hours=-1)
        text = r.stdout + r.stderr
        self.assertEqual(r.returncode, 3, text)
        self.assertGreaterEqual(self.waited(text), 3, f"a cutoff 5 s out (read an hour early) ended the gate at once: {text}")
        self.assertLessEqual(self.waited(text), 6, text)
        self.assert_nothing_dispatched(share)

    @staticmethod
    def run_reaped(p: subprocess.Popen, timeout: float) -> tuple[str, bool]:
        try:
            out, err = p.communicate(timeout=timeout)
            return out + err, False
        except subprocess.TimeoutExpired:
            p.kill()
            out, err = p.communicate()
            return out + err, True

    def test_r11_adv_d38e2ab8_a1_a_gate_that_waited_past_the_cutoff_submits_no_probe(self) -> None:
        # adversary-d38e2ab8.json A1: the cutoffs clamp $deadline / $gateEnd (Wait-VenueQuiet.ps1 :285-301), but the queue gate returned CLEAR BEFORE any expiry check, and the
        # main loop then wrote and submitted a probe (:1602-1608) after the caller's end. The case that wait makes: a busy queue, the gate polls up to the cutoff (-GatePollSec 30
        # sleeps straight to $gateEnd), and the queue is empty at the read just past it. That probe is one this script WAITED for: no job is written or submitted, GATE_CUTOFF, exit 3
        # (the GATE_BUSY code every caller reads as "no probe ran"). The queued job is removed only after the gate log shows the busy read, so the ordering is not a timing guess.
        for name in ("wait-until-utc", "wait-until-ts"):
            with self.subTest(cutoff=name):
                share = self.case / f"busy-then-empty-{name}"
                (share / "inbox").mkdir(parents=True)
                (share / "running").mkdir()
                queued = share / "inbox" / "someone-else.job.ps1"
                queued.write_text("# queued by another lane\n", encoding="utf-8")
                work = self.case / f"quiet-work-{name}"
                work.mkdir()
                log = work / "gate.log"
                cutoff_sec = 10
                if name == "wait-until-utc":
                    extra = ["-WaitUntilUtc", utc_iso(datetime.now(timezone.utc) + timedelta(seconds=cutoff_sec))]
                else:
                    hz = self.qpc_hz()
                    extra = ["-WaitUntilTs", str(self.qpc_now() + cutoff_sec * hz)]
                argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(QUIET), "-Venue", "bachelor", "-WorkDir", str(work), "-GateLog", str(log), "-AgentShare",
                        str(share), "-AllowShareOverride", "-MaxWaitSec", "240", "-MaxGateSec", "240", "-GatePollSec", "30", "-ReadAttempts", "1", "-ReadBackoffSec", "0", *extra]
                p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                seen_busy = False
                t = time.monotonic()
                while time.monotonic() - t < cutoff_sec - 1 and p.poll() is None:
                    if log.exists() and "queued=1 running=0" in log.read_text(encoding="utf-8", errors="replace"):
                        seen_busy = True
                        break
                    time.sleep(0.1)
                queued.unlink()
                text, hung = self.run_reaped(p, 60)
                self.assertTrue(seen_busy, f"the gate never logged the busy read before the cutoff (host too slow for this case): {text}")
                submitted = sorted(q.name for q in (share / "inbox").iterdir())
                written = sorted(q.name for q in work.glob("venue-quiet-probe-*.job.ps1"))
                self.assertFalse(hung, f"still running 60 s after the cutoff (a probe was submitted and waited on the agent): inbox={submitted} {text}")
                self.assertEqual(submitted, [], f"a probe job was submitted after the cutoff: {text}")
                self.assertEqual(written, [], f"a probe job was written after the cutoff: {text}")
                self.assertEqual(p.returncode, 3, text)
                self.assertRegex(text, r"(?m)^GATE quiet-probe bachelor queued=0 running=0 ", "the gate must have read the queue empty past the cutoff, else this is not A1's case")
                self.assertRegex(text, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ ", text)

    def qpc_now(self) -> int:
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", "[Diagnostics.Stopwatch]::GetTimestamp()"], capture_output=True, text=True, timeout=60)
        return int(r.stdout.strip())

    def qpc_hz(self) -> int:
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", "[Diagnostics.Stopwatch]::Frequency"], capture_output=True, text=True, timeout=60)
        return int(r.stdout.strip())

    def test_r11_adv_7fdbd64d_a1_a_zero_wait_cutoff_keeps_the_first_measurement(self) -> None:
        # adversary-7fdbd64d.json A1: -ProbeMaxWaitSec 0 (accepted) makes the runner's cutoff the dispatch itself, so a cutoff that refused EVERY probe past it refused the
        # first measurement too: every probe GATE_BUSY, no leg ever run, LEASE_IDLE_CHURN. The first probe of a gate that is CLEAR at its first read is the caller's own dispatch and
        # is submitted, as -MaxWaitSec 0 always was. Here um-run finds no agent heartbeat at the scratch share and refuses at once (VENUE_QUIET_UNKNOWN, exit 6): the job file was
        # written and submission was attempted, which is the behaviour pinned. No GATE_CUTOFF line.
        past = utc_iso(datetime.now(timezone.utc) - timedelta(seconds=1))
        for name, extra in (("wait-until-utc", ["-WaitUntilUtc", past]), ("wait-until-ts", ["-WaitUntilTs", "1"]), ("both", ["-WaitUntilUtc", past, "-WaitUntilTs", "1"])):
            with self.subTest(cutoff=name):
                share = self.case / f"empty-share-{name}"
                (share / "inbox").mkdir(parents=True)
                (share / "running").mkdir()
                work = self.case / f"quiet-work-zero-{name}"
                argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(QUIET), "-Venue", "bachelor", "-WorkDir", str(work), "-AgentShare", str(share),
                        "-AllowShareOverride", "-MaxWaitSec", "0", "-MaxGateSec", "240", "-GatePollSec", "1", "-ReadAttempts", "1", "-ReadBackoffSec", "0", *extra]
                text, hung = self.run_reaped(subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True), 120)
                self.assertFalse(hung, text)
                written = sorted(q.name for q in work.glob("venue-quiet-probe-*.job.ps1")) if work.exists() else []
                self.assertEqual(len(written), 1, f"the first measurement of a zero wait was refused: {text}")
                self.assertNotIn("GATE_CUTOFF", text)
                self.assertIn("No agent heartbeat", text, "um-run must have been called for the probe (the scratch share has no agent)")

    def test_adversary_bc0614c0_a1_a_hard_cutoff_refuses_even_the_first_probe_of_a_clear_gate(self) -> None:
        # adversary-bc0614c0.json A1: -WaitUntilUtc / -WaitUntilTs leave the caller's own first dispatch alone (a gate CLEAR at its first read submits it, however late), so a thermal re-probe
        # whose run deadline passed between the runner's admission and this script's start was still submitted. -HardCutoffUtc has no such exemption: past it nothing is written or
        # submitted, GATE_CUTOFF, exit 3. A hard cutoff still ahead changes nothing (the first measurement is taken); a value that is not an instant is refused (exit 2), never ignored.
        past = utc_iso(datetime.now(timezone.utc) - timedelta(seconds=1))
        ahead = utc_iso(datetime.now(timezone.utc) + timedelta(seconds=300))
        for name, extra, refused in (("hard-past", ["-HardCutoffUtc", past], True), ("hard-past-with-wait-past", ["-WaitUntilUtc", past, "-HardCutoffUtc", past], True),
                                     ("hard-ahead", ["-HardCutoffUtc", ahead], False), ("wait-past-only", ["-WaitUntilUtc", past], False)):
            with self.subTest(cutoff=name):
                share = self.case / f"empty-share-{name}"
                (share / "inbox").mkdir(parents=True)
                (share / "running").mkdir()
                work = self.case / f"quiet-work-hard-{name}"
                argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(QUIET), "-Venue", "bachelor", "-WorkDir", str(work), "-AgentShare", str(share),
                        "-AllowShareOverride", "-MaxWaitSec", "60", "-MaxGateSec", "240", "-GatePollSec", "1", "-ReadAttempts", "1", "-ReadBackoffSec", "0", *extra]
                text, hung = self.run_reaped(subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True), 120)
                self.assertFalse(hung, text)
                written = sorted(q.name for q in work.glob("venue-quiet-probe-*.job.ps1")) if work.exists() else []
                if refused:
                    self.assertEqual(written, [], f"a probe job was written past the hard cutoff: {text}")
                    self.assertEqual(sorted(q.name for q in (share / "inbox").iterdir()), [], text)
                    # r11 pass 2 (adversary-6b6d0739.json A1): past the hard cutoff not even the queue gate's share read starts. LEGS-2 r1 (adversary-23f9e1d1.json A2): a cutoff already past at
                    # entry is refused at the STARTUP ask, before the work dir is created (phase=startup), so the gate is never reached
                    self.assertRegex(text, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=startup", text)
                    self.assertFalse(work.exists(), f"the work dir was created past the hard cutoff: {text}")
                else:
                    self.assertEqual(len(written), 1, f"the first measurement was refused with no hard cutoff in the past: {text}")
                    self.assertNotIn("GATE_CUTOFF", text)
        bad = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(QUIET), "-Venue", "bachelor", "-WorkDir", str(self.case / "quiet-work-hard-bad"), "-AgentShare", str(self.case / "empty-share-hard-ahead"),
                              "-AllowShareOverride", "-HardCutoffUtc", "11/14/2026"], capture_output=True, text=True, timeout=120)
        self.assertEqual(bad.returncode, 2, bad.stdout + bad.stderr)
        self.assertIn("USAGE -HardCutoffUtc", bad.stdout)

    def test_adversary_8e715b8d_a2_a_hard_cutoff_on_the_monotonic_counter_ends_the_first_probe_whatever_the_wall_clock_says(self) -> None:
        # adversary-8e715b8d.json A2: -HardCutoffUtc is a WALL instant while -WaitUntilTs is read in the child's monotonic frame, so a wall clock stepped back during the child's startup left the
        # hard cutoff in the future and the expired -WaitUntilTs was first-probe-exempted: a probe was written and submitted past the caller's cutoff. -HardCutoffTs is the same instant on the
        # counter the caller and the child share; the earlier of the two ends the wait with no first-probe exemption. A counter value still ahead changes nothing.
        ahead = utc_iso(datetime.now(timezone.utc) + timedelta(seconds=300))
        hz = self.qpc_hz()
        for name, extra, refused in (("ts-expired-wall-ahead", ["-HardCutoffUtc", ahead, "-HardCutoffTs", "1"], True),
                                     ("ts-expired-alone", ["-HardCutoffTs", "1"], True),
                                     ("ts-ahead-wall-ahead", ["-HardCutoffUtc", ahead, "-HardCutoffTs", str(self.qpc_now() + 300 * hz)], False)):
            with self.subTest(cutoff=name):
                share = self.case / f"empty-share-a2-{name}"
                (share / "inbox").mkdir(parents=True)
                (share / "running").mkdir()
                work = self.case / f"quiet-work-a2-{name}"
                argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(QUIET), "-Venue", "bachelor", "-WorkDir", str(work), "-AgentShare", str(share),
                        "-AllowShareOverride", "-MaxWaitSec", "60", "-MaxGateSec", "240", "-GatePollSec", "1", "-ReadAttempts", "1", "-ReadBackoffSec", "0", *extra]
                text, hung = self.run_reaped(subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True), 120)
                self.assertFalse(hung, text)
                written = sorted(q.name for q in work.glob("venue-quiet-probe-*.job.ps1")) if work.exists() else []
                if refused:
                    self.assertEqual(written, [], f"a probe job was written past the monotonic hard cutoff: {text}")
                    # r11 pass 2 (adversary-6b6d0739.json A1): past the hard cutoff no share read starts either. LEGS-2 r1 (adversary-23f9e1d1.json A2): an expired counter cutoff is refused at the
                    # STARTUP ask, before the work dir is created (phase=startup)
                    self.assertRegex(text, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=startup", text)
                    self.assertFalse(work.exists(), f"the work dir was created past the hard cutoff: {text}")
                else:
                    self.assertEqual(len(written), 1, f"the first measurement was refused with the monotonic hard cutoff still ahead: {text}")
                    self.assertNotIn("GATE_CUTOFF", text)
        bad = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(QUIET), "-Venue", "bachelor", "-WorkDir", str(self.case / "quiet-work-a2-bad"),
                              "-AgentShare", str(self.case / "empty-share-a2-ts-ahead-wall-ahead"), "-AllowShareOverride", "-HardCutoffTs", "-5"], capture_output=True, text=True, timeout=120)
        self.assertNotEqual(bad.returncode, 0, "a negative -HardCutoffTs must be refused")

    def test_adversary_8e715b8d_a1_a_hard_cutoff_goes_to_um_run_as_the_jobs_not_after_and_the_runner_hands_over_the_counter_instant(self) -> None:
        # adversary-8e715b8d.json A1: the three asks refuse a probe BEFORE um-run, but a stall inside um-run (the share-root read) after the last ask still dropped the job past the cutoff, and
        # the after-probe ask cannot undo a job already published. So the hard cutoff is also the job's own notAfterUtc (um-run -NotAfterUtc -> the claim's meta.json): an agent that sees the
        # job late refuses it. A2: the runner gives the same instant on the shared counter (-HardCutoffTs), placed in the same stretch as -HardCutoffUtc, before the last deadline re-read.
        quiet = QUIET.read_text(encoding="utf-8")
        call = quiet[quiet.index("$out = @(& $umRun "):]
        call = call[:call.index("\n")]
        self.assertIn("@umNotAfter", call, "the um-run call carries the hard cutoff as the job's -NotAfterUtc")
        # adversary-30a7d87c.json A1: the value is a REAL wall instant from Get-HardCutoffNotAfterUtc (the caller's wall instant and the counter cutoff converted on the wall clock and counter
        # read now), never $hardCutoff, which is in the child's synthetic frame ($t0 plus the time since $t0Ts)
        self.assertRegex(quiet, r"\$umNotAfter\['NotAfterUtc'\]\s*=\s*\(Get-HardCutoffNotAfterUtc \$hardWallUtc \$HardCutoffTs \$naUtc \$naTs ")
        self.assertNotRegex(quiet, r"\$umNotAfter\['NotAfterUtc'\]\s*=\s*\$hardCutoff")
        self.assertIn("[string]$NotAfterUtc", (QUIET.parent.parent / "um-run.ps1").read_text(encoding="utf-8"), "um-run still takes -NotAfterUtc")
        runner = (QUIET.parent / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8").replace("\r\n", "\n")
        fn = runner[runner.index("function Invoke-QuietProbe"):runner.index("function Get-OpenDispatchRefusal")]
        self.assertIn("'-HardCutoffTs'", fn)
        self.assertLess(fn.index("'-HardCutoffUtc'"), fn.index("'-HardCutoffTs'"))
        self.assertLess(fn.index("'-HardCutoffTs'"), fn.index("$captured = @(& $pwshExe @qArgs"))

    def test_adversary_c270ccf0_a1_um_runs_own_waits_end_by_the_hard_cutoff_checked_against_an_exact_oracle(self) -> None:
        # adversary-c270ccf0.json A1: the hard cutoff was asked only BEFORE um-run and after it returned; um-run's own synchronous waits (-TimeoutSec 120, -MaxQueueWaitSec 300,
        # -MaxClaimedWaitSec 120, the admission wait) were fixed, so a probe submitted with 5 s left held the caller ~25 s past the cutoff (an unclaimed job ~300 s). The call now passes
        # Get-UmRunProbeWaits' four waits, built from the time left read right before it. Property: for generated time-left values (an exact oracle, integer floor of a Fraction), either
        # nothing is submitted (too little left for the probe's minimum run, one queue second and the slack) or the four waits plus the slack fit in the whole seconds left, none above its
        # default; with no hard cutoff, or with room for every default, the defaults pass unchanged.
        import random
        from fractions import Fraction
        quiet = QUIET.read_text(encoding="utf-8")
        call = quiet[quiet.index("$out = @(& $umRun "):]
        call = call[:call.index("\n")]
        for p in ("TimeoutSec", "MaxQueueWaitSec", "MaxClaimedWaitSec", "MaxAdmissionWaitSec"):
            self.assertIn(f"-{p} $umWaits.{p} ", call, "each of um-run's waits is the cut one")
        # r9 pass 3 (adversary-bab29ded.json A2): the call is the top-level $script:UmRunWorker literal, so the loop is read up to where it hands over the call's arguments
        loop = quiet[quiet.rindex("if (Test-WaitCutoffRefusesProbe) {", 0, quiet.index("$umArgs = @(")):quiet.index("$umArgs = @(")]
        self.assertIn("$umWaits = Get-UmRunProbeWaits $(if ($null -ne $hardCutoff) { ($hardCutoff - (Get-WaitNowUtc)).TotalSeconds }", loop, "the time left is read after the last ask, right before um-run")
        self.assertIn("if ($null -eq $umWaits) { Write-UmRunWaitsCutoff \"(written, not submitted)", loop, "too little left submits nothing")
        # r9 pass 2 (adversary-84291577.json A1): with a hard cutoff the call itself is waited for only until the cutoff
        self.assertIn("$umRes = $(if ($null -eq $hardCutoff) { [pscustomobject]@{ timedOut = $false; notStarted = $false; out = @(& $script:UmRunWorker @umArgs) } } else { Invoke-UmRunByHardCutoff $umArgs })", quiet)   # LEGS-2 r1 (adversary-915c99c5.json A2): the result carries .notStarted
        self.assertEqual(quiet.count("$script:UmRunWorker = {"), 1, "the worker literal has one writer")
        rng = random.Random(20261129)
        lefts = [Fraction(-5), Fraction(0), Fraction(999, 1000), Fraction(5), Fraction(9), Fraction(99, 10), Fraction(10), Fraction(21, 2), Fraction(11), Fraction(14),
                 Fraction(25), Fraction(259, 10), Fraction(26), Fraction(53, 2), Fraction(27), Fraction(40),
                 Fraction(245), Fraction(250), Fraction(545), Fraction(546), Fraction(7745), Fraction(10 ** 6)]
        lefts += [Fraction(rng.randrange(-2000, 1_000_000), 1000) for _ in range(40)] + [Fraction(rng.randrange(0, 9000)) for _ in range(20)]
        cases = [(left, adm) for adm in (7200, 60, 1) for left in lefts]
        ps_cases = ", ".join(f"@({float(left)!r}, {adm})" for left, adm in cases)
        script = (
            "$ast = [System.Management.Automation.Language.Parser]::ParseFile('" + str(QUIET).replace("'", "''") + "', [ref]$null, [ref]$null)\n"
            "foreach ($n in 'UmRunSlackSec', 'UmRunProbeMinSec', 'UmRunProbeRunSec', 'UmRunProbeGraceSec') { . ([scriptblock]::Create($ast.Find({ param($x) $x -is [System.Management.Automation.Language.AssignmentStatementAst] -and $x.Left.Extent.Text -ceq ('$' + $n) }, $true).Extent.Text)) }\n"
            ". ([scriptblock]::Create($ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Get-UmRunProbeWaits' }, $true).Extent.Text))\n"
            "$rows = @(foreach ($c in @(" + ps_cases + ")) { $w = Get-UmRunProbeWaits ([double]$c[0]) ([int]$c[1]); if ($null -eq $w) { $null } else { [pscustomobject]$w } })\n"
            "$none = Get-UmRunProbeWaits $null 7200\n"
            "ConvertTo-Json -Compress -Depth 4 -InputObject ([ordered]@{ slack = $UmRunSlackSec; min = $UmRunProbeMinSec; run = $UmRunProbeRunSec; grace = $UmRunProbeGraceSec; rows = $rows; none = [pscustomobject]$none })\n"
        )
        out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        got = json.loads(out.stdout.strip().splitlines()[-1])
        defaults = lambda adm: {"TimeoutSec": 120, "MaxQueueWaitSec": 300, "MaxClaimedWaitSec": 120, "MaxAdmissionWaitSec": adm}  # noqa: E731
        self.assertEqual(got["none"], defaults(7200), "no hard cutoff: the defaults, unchanged")
        slack = got["slack"]
        # r11 (key3 B1): the refusal floor is the MEASURED probe runtime (never a run budget cut below it), so "too little left" is under that plus a queue second and the slack
        # LEGS-2 r2 (fable key3 r1 B1): and the claimed grace is never cut either, so the floor is the uncut run budget plus that grace
        run_floor = max(got["min"], got["run"])
        minimum = run_floor + got["grace"]
        self.assertGreaterEqual(slack, 1)
        self.assertEqual(len(got["rows"]), len(cases))
        for (left, adm), w in zip(cases, got["rows"]):
            whole = left.numerator // left.denominator   # the exact whole seconds left
            with self.subTest(left=str(left), adm=adm):
                if w is None:
                    self.assertLess(whole - slack, minimum + 1, f"refused with room for the probe: {whole} s left")
                    continue
                self.assertGreaterEqual(whole - slack, minimum + 1, f"submitted with too little left for the measured probe run: {whole} s, {w}")
                self.assertLessEqual(sum(w.values()) + slack, whole, f"um-run's waits outlive the hard cutoff: {whole} s left, {w}")
                for k, d in defaults(adm).items():
                    self.assertLessEqual(w[k], d, f"{k} raised above its default: {w}")
                    self.assertGreaterEqual(w[k], 0, w)
                self.assertGreaterEqual(w["TimeoutSec"], run_floor, w)
                self.assertGreaterEqual(w["MaxClaimedWaitSec"], got["grace"], f"the claimed grace is cut: {w}")
                self.assertGreaterEqual(w["MaxQueueWaitSec"], 1, w)
                # adversary-9da9fdab.json A2, r11 key3 B1: every submitted probe's run budget covers the measured probe run (a probe cut below it ended exit 6, not DEADLINE)
                self.assertGreaterEqual(w["TimeoutSec"], got["run"], f"the run budget is cut below the probe job's measured run: {whole} s left, {w}")
                if whole >= slack + 120 + 300 + 120 + adm:
                    self.assertEqual(w, defaults(adm), "room for every default: unchanged")

    # submit (GATE line) to answer (PROBE line), in seconds, of the seven Bachelor quiet probes in
    # .claude-state/fleet-runs/lane-BACHELOR-1457-CPU-HEADROOM-ORDER-CONTROL-1-r1-20261128T1245Z/batch/quiet-01..06-*.out.txt (key3 opus r10 B1 quoted the same receipts)
    MEASURED_BACHELOR_PROBE_SEC = (63, 80, 128, 66, 81, 74, 84)

    def test_r11_key3_b1_the_probe_run_budget_is_the_measured_runtime_or_nothing_is_submitted(self) -> None:
        # key3 opus B1 on b73beafc: Get-UmRunProbeWaits sized the cut run budget from a 40 s estimate, but Bachelor probes take 63-128 s, so with 100 s left before -HardCutoffUtc the
        # probe got TimeoutSec 48, um-run gave up UNRESOLVED, the gate exited 6 (VENUE_QUIET_UNKNOWN) and the batch stopped PROBE_VENUE_QUIET_UNKNOWN instead of DEADLINE. Catalogue row:
        # -HardCutoffUtc now+100 s on Bachelor -> run budget >= the measured runtime, or nothing is submitted (GATE_CUTOFF phase=um-run-waits, exit 3); never exit 6.
        import math
        from fractions import Fraction
        s = sorted(self.MEASURED_BACHELOR_PROBE_SEC)
        pos = Fraction(9, 10) * (len(s) - 1)
        lo = pos.numerator // pos.denominator
        p90 = s[lo] + (pos - lo) * (s[lo + 1] - s[lo])   # exact linear-interpolation p90
        lefts = (100, 105, 106, 107, 110, 150, 209, 210, 250, 700, 10 ** 6)
        script = (
            "$ast = [System.Management.Automation.Language.Parser]::ParseFile('" + str(QUIET).replace("'", "''") + "', [ref]$null, [ref]$null)\n"
            "foreach ($n in 'UmRunSlackSec', 'UmRunProbeMinSec', 'UmRunProbeRunSec', 'UmRunProbeGraceSec') { . ([scriptblock]::Create($ast.Find({ param($x) $x -is [System.Management.Automation.Language.AssignmentStatementAst] -and $x.Left.Extent.Text -ceq ('$' + $n) }, $true).Extent.Text)) }\n"
            ". ([scriptblock]::Create($ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Get-UmRunProbeWaits' }, $true).Extent.Text))\n"
            "$rows = @(foreach ($l in @(" + ", ".join(str(x) for x in lefts) + ")) { $w = Get-UmRunProbeWaits ([double]$l) 7200; if ($null -eq $w) { 'null' } else { [string]$w.TimeoutSec } })\n"
            "ConvertTo-Json -Compress -InputObject ([ordered]@{ slack = $UmRunSlackSec; run = $UmRunProbeRunSec; grace = $UmRunProbeGraceSec; rows = $rows })\n"
        )
        out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        got = json.loads(out.stdout.strip().splitlines()[-1])
        run, slack, grace = got["run"], got["slack"], got["grace"]
        self.assertGreaterEqual(run, math.ceil(p90), f"the probe runtime constant is below the measured Bachelor p90 ({float(p90)} s): {run}")
        self.assertLessEqual(run, 120, "the measured runtime fits um-run's 120 s run default")
        # LEGS-2 r2 (fable key3 r1 B1): the uncut run budget plus the uncut grace cover the SLOWEST measured probe, not only its p90
        self.assertGreaterEqual(run + grace, max(self.MEASURED_BACHELOR_PROBE_SEC), "the run budget and grace do not cover the slowest measured probe")
        for left, row in zip(lefts, got["rows"]):
            with self.subTest(left=left):
                if left - slack < run + grace + 1:
                    self.assertEqual(row, "null", f"{left} s left is under the measured run plus a queue second and the slack, yet a probe would be submitted: TimeoutSec {row}")
                else:
                    self.assertNotEqual(row, "null", f"{left} s left has room for the measured run, yet nothing is submitted")
                    self.assertGreaterEqual(int(row), run, f"{left} s left: the run budget is cut below the measured probe run")
        # the process row: the real script (its own measured constant), a fake um-run, -HardCutoffUtc now+100 s. Nothing is submitted, exit 3, never exit 6 / VENUE_QUIET_UNKNOWN
        share = self.case / "empty-share-r11-b1"
        (share / "inbox").mkdir(parents=True)
        (share / "running").mkdir()
        quiet, root = self.fake_umrun_tree("r11-b1", [{"samples": [1, 1, 1]}], measured_runtime=True)
        cutoff = (datetime.now(timezone.utc) + timedelta(seconds=100)).replace(microsecond=0)
        argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(self.case / "quiet-work-r11-b1"),
                "-AgentShare", str(share), "-AllowShareOverride", "-MaxWaitSec", "240", "-MaxGateSec", "240", "-GatePollSec", "1", "-RecheckSec", "1",
                "-ReadAttempts", "1", "-ReadBackoffSec", "0", "-ForeignFloorProbes", "0", "-HardCutoffUtc", utc_iso(cutoff)]
        proc = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        text, hung = self.run_reaped(proc, 120)
        self.assertFalse(hung, text)
        self.assertEqual(self.umrun_call_starts(root), [], f"a probe was submitted with too little room for its measured run: {text}")
        self.assertEqual(proc.returncode, 3, f"too little room for the measured probe run must end exit 3 (DEADLINE at the batch), never 6: {text}")
        self.assertRegex(text, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=um-run-waits job=venue-quiet-probe-\S+ \(written, not submitted\)", text)
        self.assertNotRegex(text, r"(?m)^(QUIET|COOLDOWN_UNMET) mean=|^VENUE_QUIET_UNKNOWN ", text)
        # and the batch reads that exit 3 as GATE_BUSY (a retry whose loop top ends DEADLINE), never as VENUE_QUIET_UNKNOWN (exit 6, PROBE_VENUE_QUIET_UNKNOWN)
        batch = (QUIET.parent / "Invoke-VenueLeaseBatch.ps1").read_text(encoding="utf-8")
        self.assertIn("        3 { 'GATE_BUSY' }", batch)

    # ---------------------------------------------------------------- BENCH-THERMAL-GATE-CPU-UNPACED-LEGS-2 r2 (sol r1 B1 = adversary-0ef116c9.json A1; fable key3 r1 B1)
    # THE ONE RULE: with a hard cutoff a probe is submitted only when um-run's UNCUT run budget and claimed grace (together they cover the slowest measured Bachelor probe), one
    # queue second and the slack fit the room left, computed FRESH from the clock immediately before the um-run launch (never from waits cached before the runspace was prepared);
    # otherwise GATE_CUTOFF phase=um-run-waits, exit 3. And a give-up of um-run on a queue or admission wait this script cut is that same refusal, never VENUE_QUIET_UNKNOWN exit 6.
    PROBE_CONSTANTS = ("UmRunSlackSec", "UmRunProbeMinSec", "UmRunProbeRunSec", "UmRunProbeGraceSec", "UmRunProbeSlowestSec")

    def probe_constants_ps(self) -> str:
        return ("$ast = [System.Management.Automation.Language.Parser]::ParseFile('" + str(QUIET).replace("'", "''") + "', [ref]$null, [ref]$null)\n"
                "foreach ($n in '" + "', '".join(self.PROBE_CONSTANTS) + "') { Set-Variable -Name $n -Value $null; $a = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.AssignmentStatementAst] -and $x.Left.Extent.Text -ceq ('$' + $n) }, $true); if ($a) { . ([scriptblock]::Create($a.Extent.Text)) } }\n")

    def test_r13_fable_key3_b1_a_submitted_probe_keeps_the_uncut_run_budget_and_grace_that_cover_the_slowest_measured_probe(self) -> None:
        # fable key3 r1 B1 on 0ef116c9: with 107-423 s left Get-UmRunProbeWaits cut the claimed grace to 0 (and the run budget to 102-120 s), below the 128 s probe of the measured set:
        # um-run gave up UNRESOLVED at claim + 102 s, the gate exited 6 (VENUE_QUIET_UNKNOWN) and the batch stopped PROBE_VENUE_QUIET_UNKNOWN instead of DEADLINE. Every submitted
        # probe now keeps um-run's uncut run budget (120 s) and claimed grace (120 s), whose sum covers the slowest measured probe; under that room nothing is submitted.
        slowest = max(self.MEASURED_BACHELOR_PROBE_SEC)
        lefts = (100, 107, 150, 200, 243, 244, 248, 249, 250, 300, 423, 424, 545, 546, 700, 10 ** 6)
        script = (self.probe_constants_ps() + self.lift("Get-UmRunProbeWaits")
                  + "$rows = @(foreach ($l in @(" + ", ".join(str(x) for x in lefts) + ")) { $w = Get-UmRunProbeWaits ([double]$l) 120; if ($null -eq $w) { $null } else { [pscustomobject]$w } })\n"
                  "ConvertTo-Json -Compress -Depth 4 -InputObject ([ordered]@{ slowest = $UmRunProbeSlowestSec; rows = $rows })\n")
        out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        got = json.loads(out.stdout.strip().splitlines()[-1])
        self.assertEqual(got["slowest"], slowest, "the script's slowest measured probe is the measured set's")
        self.assertEqual(len(got["rows"]), len(lefts))
        for left, w in zip(lefts, got["rows"]):
            with self.subTest(left=left):
                if w is None:
                    continue
                self.assertEqual((w["TimeoutSec"], w["MaxClaimedWaitSec"]), (120, 120), f"{left} s left: um-run's run budget or claimed grace was cut: {w}")
                self.assertGreaterEqual(w["TimeoutSec"] + w["MaxClaimedWaitSec"], slowest, w)
                self.assertGreaterEqual(w["MaxQueueWaitSec"], 1, w)
                self.assertLessEqual(sum(w.values()) + 4, left, w)
        self.assertIsNone(got["rows"][lefts.index(150)], "150 s left (fable's input) has no room for the uncut run budget and grace, yet a probe would be submitted")
        self.assertIsNotNone(got["rows"][-1], "the control (room for every default) submits")
        # the process row: the real script (its own measured constants), a fake um-run, -HardCutoffUtc now+150 s: nothing submitted, exit 3, never 6 / VENUE_QUIET_UNKNOWN
        share = self.case / "empty-share-r13-fable-b1"
        (share / "inbox").mkdir(parents=True)
        (share / "running").mkdir()
        quiet, root = self.fake_umrun_tree("r13-fable-b1", [{"samples": [1, 1, 1]}], measured_runtime=True)
        cutoff = (datetime.now(timezone.utc) + timedelta(seconds=150)).replace(microsecond=0)
        argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(self.case / "quiet-work-r13-fable-b1"),
                "-AgentShare", str(share), "-AllowShareOverride", "-MaxWaitSec", "240", "-MaxGateSec", "240", "-GatePollSec", "1", "-RecheckSec", "1",
                "-ReadAttempts", "1", "-ReadBackoffSec", "0", "-ForeignFloorProbes", "0", "-MaxAdmissionWaitSec", "120", "-HardCutoffUtc", utc_iso(cutoff)]
        proc = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        text, hung = self.run_reaped(proc, 120)
        self.assertFalse(hung, text)
        self.assertEqual(self.umrun_call_starts(root), [], f"a probe was submitted with too little room for the uncut run budget and grace: {text}")
        self.assertEqual(proc.returncode, 3, text)
        self.assertRegex(text, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=um-run-waits job=venue-quiet-probe-\S+ \(written, not submitted\)", text)
        self.assertNotRegex(text, r"(?m)^(QUIET|COOLDOWN_UNMET) mean=|^VENUE_QUIET_UNKNOWN ", text)

    def test_r13_sol_b1_the_um_run_waits_are_computed_fresh_at_the_launch_not_cached_before_the_preparation(self) -> None:
        # sol r1 B1 = adversary-0ef116c9.json A1: the waits were computed (150 s left) BEFORE the um-run runspace was prepared, and the launch only asked whether the cutoff had
        # passed, so a caller held in the preparation until 30 s were left launched um-run with waits totalling ~150 s. (1) the subject's own Invoke-UmRunByHardCutoff handed waits
        # cached at 300 s left, the cutoff now 30 s out: um-run is NOT launched (.notStarted); the control (400 s out) launches it with waits computed at the launch.
        for name, offset, want_run in (("stale-cache-30s-left", 30, False), ("control-400s-left", 400, True)):
            with self.subTest(case=name):
                marker = self.case / f"umrun-r13-sol-b1-{name}.json"
                script = (
                    "Set-StrictMode -Version 2\n" + self.probe_constants_ps() + self.lift("Test-HardCutoffPassed", "Get-UmRunProbeWaits", "Invoke-UmRunByHardCutoff")
                    + "$MaxAdmissionWaitSec = 120; function Get-WaitNowUtc { [DateTime]::UtcNow }\n"
                    "$cached = Get-UmRunProbeWaits 300.0 120\n"
                    f"$hardCutoff = [DateTime]::UtcNow.AddSeconds({offset})\n"
                    "$script:UmRunWorker = { param($umRun, $jobFile, $jobId, $agentShare, $umWaits, $umNotAfter) [IO.File]::WriteAllText($umRun, (ConvertTo-Json -Compress -InputObject ([pscustomobject]$umWaits))); 'ok' }\n"
                    f"$r = Invoke-UmRunByHardCutoff @('{marker}', 'job', 'id', 'share', $cached, @{{}})\n"
                    "ConvertTo-Json -Compress -InputObject ([ordered]@{ cachedNull = ($null -eq $cached); notStarted = [bool]$r.notStarted; timedOut = [bool]$r.timedOut })\n"
                )
                out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
                self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
                got = json.loads(out.stdout.strip().splitlines()[-1])
                self.assertFalse(got["cachedNull"], got)
                self.assertEqual(marker.exists(), want_run, f"um-run {'was not launched' if want_run else 'was launched with waits cached before the preparation'}: {got}")
                self.assertEqual(got["notStarted"], not want_run, got)
                self.assertFalse(got["timedOut"], got)
                if want_run:
                    w = json.loads(marker.read_text(encoding="utf-8"))
                    self.assertEqual((w["TimeoutSec"], w["MaxClaimedWaitSec"]), (120, 120), w)
                    self.assertLessEqual(sum(w.values()) + 4, offset, f"the launched waits outlive the hard cutoff: {w}")
        # (2) the whole script: the caller is held inside the um-run preparation (after its AddScript) until 5 s before a cutoff 20 s out, so the room is under the floor at the
        # launch: nothing is submitted, exit 3 (GATE_CUTOFF phase=um-run-waits), never a probe answer
        cutoff = (datetime.now(timezone.utc) + timedelta(seconds=20)).replace(microsecond=0)
        anchor = "    [void]$ps.AddScript($script:UmRunWorker.ToString())\n"
        quiet, root = self._seamed_quiet_tree("r13-sol-b1", anchor, anchor + "    " + self._hold_until(cutoff - timedelta(seconds=5)) + "\n")
        share = self.case / "empty-share-r13-sol-b1"
        (share / "inbox").mkdir(parents=True)
        (share / "running").mkdir()
        argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(self.case / "quiet-work-r13-sol-b1"), "-AgentShare", str(share),
                "-AllowShareOverride", "-MaxWaitSec", "240", "-MaxGateSec", "240", "-GatePollSec", "1", "-RecheckSec", "1", "-ReadAttempts", "1", "-ReadBackoffSec", "0",
                "-ForeignFloorProbes", "0", "-MaxAdmissionWaitSec", "120", "-HardCutoffUtc", utc_iso(cutoff)]
        p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        text, hung = self.run_reaped(p, 120)
        self.assertFalse(hung, text)
        self.assertEqual(self.umrun_call_starts(root), [], f"um-run was launched with waits cached before its preparation: {text}")
        self.assertEqual(p.returncode, 3, text)
        self.assertRegex(text, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=um-run-waits job=venue-quiet-probe-\S+ \(written, not submitted\)", text)
        self.assertNotRegex(text, r"(?m)^(QUIET|COOLDOWN_UNMET) mean=|^VENUE_QUIET_UNKNOWN ", text)

    def test_r13_class_a_um_run_give_up_on_a_wait_this_script_cut_is_gate_cutoff_never_exit_6(self) -> None:
        # the class sibling fable key3 r1 B1 named: the queue wait (cut to what is left, as low as 1 s) and the admission wait (as low as 0 s) are still cut to fit the cutoff, and
        # um-run's give-up on either (RETRACTED at the queue ceiling; UNRESOLVED at the admission ceiling) ended exit 6. A fake um-run that gives up that way: with a hard cutoff (the
        # waits cut) it is GATE_CUTOFF exit 3; without one (the defaults, nothing cut) it stays VENUE_QUIET_UNKNOWN exit 6.
        give_ups = (
            ("retracted", "RETRACTED: venue-quiet-probe-x reached its queue wait ceiling (-MaxQueueWaitSec 1s, 1s elapsed) with no marker ever appearing"),
            ("admission", "UNRESOLVED: venue-quiet-probe-x was held unlaunched in the agent's heavy-slot admission gate (marker last read as admission-wait, never launched) for the full -MaxAdmissionWaitSec (0s)"),
        )
        for name, msg in give_ups:
            for cut in (True, False):
                with self.subTest(give_up=name, cut=cut):
                    quiet, root = self.fake_umrun_tree(f"r13-class-{name}-{cut}", [{"samples": [1, 1, 1]}])
                    (root / "um-run.ps1").write_text("param([string]$ScriptPath, [string]$JobId, [string]$AgentShare, [int]$TimeoutSec, [int]$MaxQueueWaitSec, [int]$MaxClaimedWaitSec, [int]$MaxAdmissionWaitSec, [string]$NotAfterUtc)\n"
                                                      "[IO.File]::AppendAllText((Join-Path $PSScriptRoot 'fake-umrun-calls.txt'), ('1 {0}' -f [DateTime]::UtcNow.ToString('o')) + \"`n\")\n"
                                                      f"throw '{msg.replace(chr(39), chr(39) * 2)}'\n", encoding="utf-8")
                    share = self.case / f"empty-share-r13-class-{name}-{cut}"
                    (share / "inbox").mkdir(parents=True)
                    (share / "running").mkdir()
                    extra = ["-HardCutoffUtc", utc_iso(datetime.now(timezone.utc) + timedelta(seconds=40))] if cut else []
                    argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(self.case / f"quiet-work-r13-class-{name}-{cut}"),
                            "-AgentShare", str(share), "-AllowShareOverride", "-MaxWaitSec", "3", "-MaxGateSec", "3", "-GatePollSec", "1", "-RecheckSec", "1",
                            "-ReadAttempts", "1", "-ReadBackoffSec", "0", "-ForeignFloorProbes", "0", "-MaxAdmissionWaitSec", "120", *extra]
                    p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                    text, hung = self.run_reaped(p, 120)
                    self.assertFalse(hung, text)
                    self.assertGreaterEqual(len(self.umrun_call_starts(root)), 1, text)
                    if cut:
                        self.assertEqual(p.returncode, 3, f"a give-up on a wait cut to fit the hard cutoff ended {p.returncode}, not exit 3: {text}")
                        self.assertRegex(text, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=um-run-waits job=venue-quiet-probe-\S+ \(submitted, given up by um-run on a wait cut to fit the cutoff\)", text)
                        self.assertNotRegex(text, r"(?m)^VENUE_QUIET_UNKNOWN ", text)
                    else:
                        self.assertEqual(p.returncode, 6, f"control: an uncut give-up is VENUE_QUIET_UNKNOWN: {text}")
                        self.assertRegex(text, r"(?m)^VENUE_QUIET_UNKNOWN mean=UNKNOWN .*reason=probe-failed", text)

    def test_r11_sol_s1_a_read_retry_append_that_reaches_the_hard_cutoff_takes_no_sleep(self) -> None:
        # sol S1 on b73beafc: Read-GateCounts admitted its retry delay BEFORE the GATE_READ_RETRY append, so an append that returned at the hard cutoff was still followed by the
        # 30 s sleep and two more share reads (at cutoff + 30 s). Sol's fake-clock case, run on the subject's own Read-GateCounts and Wait-QueueGate (taken from the script's AST):
        # start 00:00:03Z, cutoff 00:01:00Z, -ReadAttempts 2, -ReadBackoffSec 30, the first reads unreadable. A retry append that ends at (or 10 s before) the cutoff takes no sleep,
        # reads nothing more and refuses GATE_CUTOFF phase=read-retry (state CUTOFF: the main loop's exit 3). The control (the append returns at once) still sleeps and reads CLEAR.
        for name, stall_to, want in (("append-to-cutoff", "$hardCutoff", "CUTOFF"), ("append-to-cutoff-less-10s", "$hardCutoff.AddSeconds(-10)", "CUTOFF"), ("control-immediate", "$null", "CLEAR")):
            with self.subTest(case=name):
                script = (
                    "$ast = [System.Management.Automation.Language.Parser]::ParseFile('" + str(QUIET).replace("'", "''") + "', [ref]$null, [ref]$null)\n"
                    ". ([scriptblock]::Create($ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Read-GateCounts' }, $true).Extent.Text))\n"
                    ". ([scriptblock]::Create($ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Wait-QueueGate' }, $true).Extent.Text))\n"
                    "$script:clock = [DateTime]::new(2026, 11, 29, 0, 0, 3, [DateTimeKind]::Utc); $t0 = $script:clock\n"
                    "$hardCutoff = [DateTime]::new(2026, 11, 29, 0, 1, 0, [DateTimeKind]::Utc); $deadline = $hardCutoff; $gateEnd = $hardCutoff\n"
                    f"$stallTo = {stall_to}\n"
                    "$Venue = 'bachelor'; $agentShare = '\\\\fake\\share'; $ReadAttempts = 2; $ReadBackoffSec = 30; $GatePollSec = 1; $setAsideRecordPattern = 'x'; $script:GateWaited = $false\n"
                    "$script:ev = [System.Collections.Generic.List[string]]::new(); $script:reads = 0\n"
                    "function Get-WaitNowUtc { $script:clock }\n"
                    "function Get-GateCount { param($Dir, $Filter, $MustExist, $ExcludePattern) $script:reads++; $script:ev.Add('READ ' + $script:clock.ToString('HH:mm:ss')); if ($script:reads -le 2) { return $null }; 0 }\n"
                    "function Write-Gate([string]$Line) { $script:ev.Add('LOG ' + $Line.Split(' ')[0]); if ($Line -like 'GATE_READ_RETRY*' -and $null -ne $stallTo) { $script:clock = $stallTo } }\n"
                    "function Write-GateRefusal([string]$Line) { $script:ev.Add('REFUSE ' + $Line) }\n"
                    "function Start-Sleep { param([int]$Seconds, [int]$Milliseconds) $script:ev.Add('SLEEP ' + $Seconds + ' at ' + $script:clock.ToString('HH:mm:ss')); $script:clock = $script:clock.AddSeconds($Seconds).AddMilliseconds($Milliseconds) }\n"
                    "Wait-QueueGate 'quiet-probe'\n"
                    "ConvertTo-Json -Compress -InputObject ([ordered]@{ state = $script:GateState; ev = @($script:ev); end = $script:clock.ToString('HH:mm:ss') })\n"
                )
                out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
                self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
                got = json.loads(out.stdout.strip().splitlines()[-1])
                ev = got["ev"]
                self.assertEqual(got["state"], want, ev)
                if want == "CLEAR":
                    self.assertIn("SLEEP 30 at 00:00:03", ev, "the control's retry must still sleep its backoff")
                    continue
                self.assertFalse([e for e in ev if e.startswith("SLEEP")], f"a retry sleep was taken after an append that left no room before the hard cutoff: {ev}")
                self.assertEqual(sum(1 for e in ev if e.startswith("READ")), 2, f"the share was read again after the cutoff: {ev}")
                self.assertTrue(any(e.startswith("REFUSE GATE_CUTOFF quiet-probe bachelor waitedSec=") and "phase=gate-read" in e for e in ev), ev)
                self.assertLessEqual(got["end"], "00:01:00", f"the gate returned past the hard cutoff: {got}")
        # the main loop exits 3 on that state (any state but CLEAR / UNREADABLE), so the probe is never written
        src = QUIET.read_text(encoding="utf-8")
        self.assertIn("    if ($script:GateState -cne 'CLEAR') { exit 3 }", src)

    def test_r11_adv_6b6d0739_a1_no_share_read_starts_after_the_hard_cutoff_and_an_unreadable_gate_past_it_is_exit_3(self) -> None:
        # adversary-6b6d0739.json A1 (introduced by r11's narrowed contract): the inbox read began at 00:00:59Z and returned unreadable at 00:01:05Z, past a 00:01:00Z cutoff; the
        # running read then STARTED after the cutoff, and the unreadable result routed to GATE_UNREADABLE (exit 4, the batch's PROBE_GATE_UNREADABLE) instead of the cutoff's exit 3.
        # Run on the subject's own Read-GateCounts and Wait-QueueGate with a fake clock: no read starts at or after the cutoff, the state is CUTOFF (exit 3), never UNREADABLE.
        # Cases: A1's input with -ReadAttempts 3 and 1; the running read ending past the cutoff unreadable; a cutoff already past at entry (no read at all); and a control.
        cases = (
            # name, ReadAttempts, inbox read end ($null = no stall), running read end, inbox value, running value, want state
            ("a1-attempts-3", 3, "[DateTime]::new(2026, 11, 29, 0, 1, 5, [DateTimeKind]::Utc)", "$null", "$null", "$null", "CUTOFF"),
            ("a1-attempts-1", 1, "[DateTime]::new(2026, 11, 29, 0, 1, 5, [DateTimeKind]::Utc)", "$null", "$null", "$null", "CUTOFF"),
            ("running-read-ends-past-unreadable", 1, "$null", "[DateTime]::new(2026, 11, 29, 0, 1, 5, [DateTimeKind]::Utc)", "0", "$null", "CUTOFF"),
            ("control-unreadable-before-cutoff", 1, "$null", "$null", "$null", "$null", "UNREADABLE"),
            ("control-clear-before-cutoff", 1, "$null", "$null", "0", "0", "CLEAR"),
        )
        for name, attempts, inbox_end, running_end, inbox_val, running_val, want in cases:
            with self.subTest(case=name):
                script = (
                    "$ast = [System.Management.Automation.Language.Parser]::ParseFile('" + str(QUIET).replace("'", "''") + "', [ref]$null, [ref]$null)\n"
                    ". ([scriptblock]::Create($ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Read-GateCounts' }, $true).Extent.Text))\n"
                    ". ([scriptblock]::Create($ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Wait-QueueGate' }, $true).Extent.Text))\n"
                    "$script:clock = [DateTime]::new(2026, 11, 29, 0, 0, 59, [DateTimeKind]::Utc); $t0 = $script:clock.AddSeconds(-56)\n"
                    "$hardCutoff = [DateTime]::new(2026, 11, 29, 0, 1, 0, [DateTimeKind]::Utc); $deadline = $hardCutoff; $gateEnd = $hardCutoff\n"
                    f"$inboxEnd = {inbox_end}; $runningEnd = {running_end}; $inboxVal = {inbox_val}; $runningVal = {running_val}\n"
                    f"$Venue = 'bachelor'; $agentShare = '\\\\fake\\share'; $ReadAttempts = {attempts}; $ReadBackoffSec = 2; $GatePollSec = 1; $setAsideRecordPattern = 'x'; $script:GateWaited = $false\n"
                    "$script:ev = [System.Collections.Generic.List[string]]::new()\n"
                    "function Get-WaitNowUtc { $script:clock }\n"
                    "function Get-GateCount { param($Dir, $Filter, $MustExist, $ExcludePattern) $inbox = $Dir -like '*\\inbox'; $script:ev.Add('READ ' + $(if ($inbox) { 'inbox' } else { 'running' }) + ' ' + $script:clock.ToString('HH:mm:ss'))\n"
                    "    $end = $(if ($inbox) { $inboxEnd } else { $runningEnd }); if ($null -ne $end) { $script:clock = $end }; if ($inbox) { $inboxVal } else { $runningVal } }\n"
                    "function Write-Gate([string]$Line) { $script:ev.Add('LOG ' + $Line.Split(' ')[0]) }\n"
                    "function Write-GateRefusal([string]$Line) { $script:ev.Add('REFUSE ' + $Line) }\n"
                    "function Start-Sleep { param([int]$Seconds, [int]$Milliseconds) $script:ev.Add('SLEEP ' + $Seconds + ' at ' + $script:clock.ToString('HH:mm:ss')); $script:clock = $script:clock.AddSeconds($Seconds).AddMilliseconds($Milliseconds) }\n"
                    "Wait-QueueGate 'quiet-probe'\n"
                    "ConvertTo-Json -Compress -InputObject ([ordered]@{ state = $script:GateState; ev = @($script:ev) })\n"
                )
                out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
                self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
                got = json.loads(out.stdout.strip().splitlines()[-1])
                ev = got["ev"]
                self.assertEqual(got["state"], want, ev)
                late = [e for e in ev if e.startswith("READ ") and e.split(" ")[2] >= "00:01:00"]
                self.assertEqual(late, [], f"a share read started at or after the hard cutoff: {ev}")
                self.assertFalse([e for e in ev if e.startswith("SLEEP")], ev)
                if want == "CUTOFF":
                    self.assertTrue(any(e.startswith("REFUSE GATE_CUTOFF quiet-probe bachelor waitedSec=") and "phase=gate-read" in e for e in ev), ev)
                    self.assertFalse([e for e in ev if e.startswith("REFUSE GATE_UNREADABLE")], ev)
        # the cutoff already past at entry: no read at all
        script = (
            "$ast = [System.Management.Automation.Language.Parser]::ParseFile('" + str(QUIET).replace("'", "''") + "', [ref]$null, [ref]$null)\n"
            ". ([scriptblock]::Create($ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq 'Read-GateCounts' }, $true).Extent.Text))\n"
            "$hardCutoff = [DateTime]::new(2026, 11, 29, 0, 1, 0, [DateTimeKind]::Utc); $deadline = $hardCutoff; $script:reads = 0; $ReadAttempts = 3; $ReadBackoffSec = 2\n"
            "function Get-WaitNowUtc { $hardCutoff.AddSeconds(1) }\n"
            "function Get-GateCount { $script:reads++; 0 }\n"
            "Read-GateCounts 'quiet-probe'\n"
            "\"reads=$($script:reads) cutoff=$($script:GateReadCutoff)\"\n"
        )
        out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertEqual(out.stdout.strip().splitlines()[-1], "reads=0 cutoff=True", out.stdout)

    # ---------------------------------------------------------------- LEGS-2 r1 (adversary-23f9e1d1.json A1, A2)
    # DEFECT_CLASS: a cutoff check placed before (not between) the steps that consume the room. ONE rule at every step boundary: parse the cutoff first, and ask it immediately
    # before EACH new share read / write / runspace launch. A step already in flight finishes; the refusal after it is exit 3.
    # LEGS-2 r2 (sol r1 B1): Invoke-UmRunByHardCutoff computes um-run's waits fresh at the launch (Get-UmRunProbeWaits); a unit row about the cutoff ask alone stubs that with room
    UMRUN_WAITS_STUB = ("function Get-UmRunProbeWaits($l, $a) { [ordered]@{ TimeoutSec = 1; MaxQueueWaitSec = 1; MaxClaimedWaitSec = 0; MaxAdmissionWaitSec = 0 } }\n"
                        "$MaxAdmissionWaitSec = 0\n")

    @staticmethod
    def lift(*names: str) -> str:
        """PowerShell that dot-sources the named functions of the subject (taken from its AST). A name the subject does not define is skipped, so a RED run fails on behaviour."""
        out = "$ast = [System.Management.Automation.Language.Parser]::ParseFile('" + str(QUIET).replace("'", "''") + "', [ref]$null, [ref]$null)\n"
        for n in names:
            out += ("$f = $ast.Find({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -eq '" + n + "' }, $true); if ($f) { . ([scriptblock]::Create($f.Extent.Text)) }\n")
        return out

    def test_r12_adv_23f9e1d1_a1_no_share_read_starts_between_a_test_path_and_the_get_child_item_after_the_hard_cutoff(self) -> None:
        # adversary-23f9e1d1.json A1: Read-GateCounts asked the cutoff before the inbox Get-GateCount, but inside it Test-Path (line 308) returned at 00:01:05Z, past a 00:01:00Z cutoff, and
        # Get-ChildItem (313) then STARTED a share read after it (the same for running\'s second Test-Path, 309). The subject's own Get-GateCount, Read-GateCounts and Wait-QueueGate
        # run with Test-Path / Get-ChildItem faked (a fake clock that Test-Path advances): no Test-Path or Get-ChildItem call starts at or after the cutoff, the state is CUTOFF (exit 3).
        past = "[DateTime]::new(2026, 11, 29, 0, 1, 5, [DateTimeKind]::Utc)"
        cases = (
            # name, ReadAttempts, {Test-Path call number: clock after it}, {call number: value}, want
            ("a1-inbox-test-path-ends-past-attempts-3", 3, {1: past}, {}, "CUTOFF"),
            ("a1-inbox-test-path-ends-past-attempts-1", 1, {1: past}, {}, "CUTOFF"),
            ("running-test-path-ends-past-true", 1, {2: past}, {}, "CUTOFF"),
            ("running-test-path-ends-past-false-no-share-probe", 1, {2: past}, {2: "$false"}, "CUTOFF"),
            ("control-both-before-cutoff", 1, {}, {}, "CLEAR"),
        )
        for name, attempts, advance, value, want in cases:
            with self.subTest(case=name):
                adv = "@{ " + "; ".join(f"{k} = {v}" for k, v in advance.items()) + " }" if advance else "@{}"
                val = "@{ " + "; ".join(f"{k} = {v}" for k, v in value.items()) + " }" if value else "@{}"
                script = (
                    self.lift("Test-HardCutoffPassed", "Get-GateCount", "Read-GateCounts", "Wait-QueueGate")
                    + "$script:clock = [DateTime]::new(2026, 11, 29, 0, 0, 59, [DateTimeKind]::Utc); $t0 = $script:clock.AddSeconds(-56)\n"
                    "$hardCutoff = [DateTime]::new(2026, 11, 29, 0, 1, 0, [DateTimeKind]::Utc); $deadline = $hardCutoff; $gateEnd = $hardCutoff\n"
                    f"$tpAdvance = {adv}; $tpValue = {val}; $script:tp = 0\n"
                    f"$Venue = 'bachelor'; $agentShare = '\\\\fake\\share'; $ReadAttempts = {attempts}; $ReadBackoffSec = 2; $GatePollSec = 1; $setAsideRecordPattern = 'x'; $script:GateWaited = $false\n"
                    "$script:ev = [System.Collections.Generic.List[string]]::new()\n"
                    "function Get-WaitNowUtc { $script:clock }\n"
                    "function Test-Path { param($LiteralPath, $PathType) $script:tp++; $n = $script:tp; $script:ev.Add('TESTPATH ' + $LiteralPath.Split('\\')[-1] + ' ' + $script:clock.ToString('HH:mm:ss'))\n"
                    "    if ($tpAdvance.ContainsKey($n)) { $script:clock = $tpAdvance[$n] }; if ($tpValue.ContainsKey($n)) { $tpValue[$n] } else { $true } }\n"
                    "function Get-ChildItem { param($LiteralPath, $Filter, $ErrorAction) $script:ev.Add('GCI ' + $LiteralPath.Split('\\')[-1] + ' ' + $script:clock.ToString('HH:mm:ss')) }\n"
                    "function Write-Gate([string]$Line) { $script:ev.Add('LOG ' + $Line.Split(' ')[0]) }\n"
                    "function Write-GateRefusal([string]$Line) { $script:ev.Add('REFUSE ' + $Line) }\n"
                    "function Start-Sleep { param([int]$Seconds, [int]$Milliseconds) $script:ev.Add('SLEEP ' + $Seconds + ' at ' + $script:clock.ToString('HH:mm:ss')); $script:clock = $script:clock.AddSeconds($Seconds).AddMilliseconds($Milliseconds) }\n"
                    "Wait-QueueGate 'quiet-probe'\n"
                    "ConvertTo-Json -Compress -InputObject ([ordered]@{ state = $script:GateState; ev = @($script:ev) })\n"
                )
                out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
                self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
                got = json.loads(out.stdout.strip().splitlines()[-1])
                ev = got["ev"]
                late = [e for e in ev if e.split(" ")[0] in ("TESTPATH", "GCI") and e.split(" ")[2] >= "00:01:00"]
                self.assertEqual(late, [], f"a share operation started at or after the hard cutoff: {ev}")
                self.assertEqual(got["state"], want, ev)
                self.assertFalse([e for e in ev if e.startswith("SLEEP")], ev)
                if want == "CUTOFF":
                    self.assertTrue(any(e.startswith("REFUSE GATE_CUTOFF quiet-probe bachelor waitedSec=") and "phase=gate-read" in e for e in ev), ev)
                    self.assertFalse([e for e in ev if e.startswith("REFUSE GATE_UNREADABLE")], ev)
                else:
                    self.assertEqual(sum(1 for e in ev if e.startswith("GCI")), 2, f"the control must still read both directories: {ev}")

    def test_r12_adv_23f9e1d1_a2_nothing_is_created_before_the_hard_cutoff_is_parsed_and_asked(self) -> None:
        # adversary-23f9e1d1.json A2: `New-Item -ItemType Directory -Force -Path $WorkDir` ran at line 263, before the cutoff was parsed (359) or asked. The real script, -WorkDir absent:
        # an expired -HardCutoffUtc / -HardCutoffTs is GATE_CUTOFF exit 3 and the directory is NOT created; an unparseable -HardCutoffUtc / -WaitUntilUtc is USAGE exit 2 and it is not
        # created either (the cutoff is parsed first). The control (no cutoff, an unreadable share) still creates it and ends exit 4.
        share = self.case / "empty-share-23f9e1d1-a2"
        (share / "inbox").mkdir(parents=True)
        (share / "running").mkdir()
        cases = (
            ("expired-utc", ["-HardCutoffUtc", "2000-01-01T00:00:00Z"], 3, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=startup", False),
            ("expired-counter", ["-HardCutoffTs", "1"], 3, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=startup", False),
            ("unparseable-hard-cutoff", ["-HardCutoffUtc", "not-an-instant"], 2, r"(?m)^USAGE -HardCutoffUtc 'not-an-instant' is not an ISO 8601 instant", False),
            ("unparseable-wait-until", ["-WaitUntilUtc", "not-an-instant"], 2, r"(?m)^USAGE -WaitUntilUtc 'not-an-instant' is not an ISO 8601 instant", False),
            ("control-no-cutoff", [], 4, r"(?m)^GATE_UNREADABLE quiet-probe bachelor ", True),
        )
        for name, extra, want_rc, want_text, want_dir in cases:
            with self.subTest(case=name):
                work = self.case / f"absent-work-23f9e1d1-{name}"
                self.assertFalse(work.exists())
                use_share = share if not want_dir else self.case / "no-such-share-23f9e1d1"
                argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(QUIET), "-Venue", "bachelor", "-WorkDir", str(work), "-AgentShare", str(use_share),
                        "-AllowShareOverride", "-MaxWaitSec", "30", "-MaxGateSec", "30", "-GatePollSec", "1", "-ReadAttempts", "1", "-ReadBackoffSec", "0", *extra]
                p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                text, hung = self.run_reaped(p, 120)
                self.assertFalse(hung, text)
                self.assertEqual(p.returncode, want_rc, text)
                self.assertRegex(text, want_text, text)
                self.assertEqual(work.exists(), want_dir, f"the work dir {'was not' if want_dir else 'was'} created: {text}")
                self.assertNotRegex(text, r"(?m)^(QUIET|COOLDOWN_UNMET) mean=|^VENUE_QUIET_UNKNOWN ", text)

    def test_r12_adv_23f9e1d1_a2_sibling_the_gate_log_runspace_and_the_um_run_runspace_are_not_launched_past_the_hard_cutoff(self) -> None:
        # A2's siblings (:285, :447): a runspace launched when the cutoff has already passed (the clock read past it after a completed call, or while the runspace was prepared) started
        # a gate-log append / the um-run call anyway. The subject's own Add-GateLogLineByHardCutoff and Invoke-UmRunByHardCutoff, with the clock past the cutoff at the ask: the append
        # file is not created, the um-run worker does not run (result .notStarted), and the control (the clock well before the cutoff) still does both.
        src = QUIET.read_text(encoding="utf-8").replace("\r\n", "\n")
        appender = [l for l in src.splitlines() if l.startswith("$script:GateLogAppender = ")]
        self.assertEqual(len(appender), 1)
        for name, offset, want in (("past-cutoff", "-5", False), ("control-before-cutoff", "60", True)):
            with self.subTest(case=name):
                log = self.case / f"gate-23f9e1d1-{name}.log"
                marker = self.case / f"umrun-23f9e1d1-{name}.marker"
                script = (
                    self.lift("Test-HardCutoffPassed", "Add-GateLogLineByHardCutoff", "Invoke-UmRunByHardCutoff")
                    + appender[0] + "\n"
                    + self.UMRUN_WAITS_STUB +
                    "$script:GateLogPs = $null; $script:GateLogGivenUp = $false\n"
                    f"$hardCutoff = [DateTime]::UtcNow.AddSeconds({offset}); function Get-WaitNowUtc {{ [DateTime]::UtcNow }}\n"
                    f"$GateLog = '{log}'; $markerPath = '{marker}'\n"
                    "$script:UmRunWorker = { param($m) [IO.File]::WriteAllText($m, 'ran'); 'ok' }\n"
                    "Add-GateLogLineByHardCutoff 'a gate line'\n"
                    "$r = Invoke-UmRunByHardCutoff @($markerPath)\n"
                    "ConvertTo-Json -Compress -InputObject ([ordered]@{ logExists = (Test-Path -LiteralPath $GateLog); markerExists = (Test-Path -LiteralPath $markerPath); timedOut = [bool]$r.timedOut; notStarted = [bool]$r.PSObject.Properties['notStarted'] -and [bool]$r.notStarted })\n"
                )
                out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
                self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
                got = json.loads(out.stdout.strip().splitlines()[-1])
                self.assertEqual(got["logExists"], want, f"gate-log append {'did not run' if want else 'ran past the cutoff'}: {got}")
                self.assertEqual(got["markerExists"], want, f"um-run worker {'did not run' if want else 'ran past the cutoff'}: {got}")
                self.assertEqual(got["notStarted"], not want, got)
                self.assertFalse(got["timedOut"], got)
        # the main loop reads that result as a refusal that submitted nothing: exit 3 (or the earlier reading's verdict refusal), never a probe answer
        self.assertIn("if ($umRes.notStarted) {", src)
        self.assertRegex(src, r"if \(\$umRes\.notStarted\) \{ Write-UmRunWaitsCutoff \"\(written, not submitted\)[^\n]*if \(\$null -ne \$last\) \{ break \}; exit 3 \}")

    def test_r12_adv_23f9e1d1_a2_sibling_a_probe_answer_read_after_the_cutoff_is_not_written_as_raw_evidence(self) -> None:
        # A2's sibling (:1818): um-run answered before the cutoff, the parent resumed after it (a seam holds it there), and the raw-evidence write STARTED anyway. The real script beside a
        # fake um-run, the seam holding the parent from the um-run return until 2 s past the cutoff: no raw file is written, the refusal is exit 3 and nothing is published.
        text = QUIET.read_text(encoding="utf-8").replace("\r\n", "\n")
        marker = "            # RAW RETENTION:"
        self.assertEqual(text.count(marker), 1, "the raw-evidence write has one marker comment")
        cutoff = (datetime.now(timezone.utc) + timedelta(seconds=14)).replace(microsecond=0)
        until = cutoff + timedelta(seconds=2)
        seam = ("            $wvqUntil = [DateTimeOffset]::Parse('" + until.isoformat() + "', [Globalization.CultureInfo]::InvariantCulture).UtcDateTime\n"
                "            $wvqMs = ($wvqUntil - [DateTime]::UtcNow).TotalMilliseconds; if ($wvqMs -gt 0) { Start-Sleep -Milliseconds ([int]$wvqMs) }\n")
        root = self.case / "fake-tree-23f9e1d1-raw"
        dv = root / "dual-venue"
        quiet = copy_with_siblings(QUIET, dv, self.fake_job_runtime(text.replace(marker, seam + marker)))
        (dv / "venues.json").write_bytes((QUIET.parent / "venues.json").read_bytes())
        (root / "um-run.ps1").write_text(self.FAKE_UMRUN, encoding="utf-8")
        (root / "fake-umrun-control.json").write_text(json.dumps({"steps": [{"samples": [1, 1, 1]}]}), encoding="utf-8")
        share = self.case / "empty-share-23f9e1d1-raw"
        (share / "inbox").mkdir(parents=True)
        (share / "running").mkdir()
        work = self.case / "quiet-work-23f9e1d1-raw"
        argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(work), "-AgentShare", str(share), "-AllowShareOverride",
                "-MaxWaitSec", "240", "-MaxGateSec", "240", "-GatePollSec", "1", "-RecheckSec", "1", "-ReadAttempts", "1", "-ReadBackoffSec", "0", "-ForeignFloorProbes", "0",
                "-HardCutoffUtc", utc_iso(cutoff)]
        p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        out, hung = self.run_reaped(p, 120)
        self.assertFalse(hung, out)
        starts = self.umrun_call_starts(root)
        self.assertEqual(len(starts), 1, f"exactly one probe must have been submitted (before the cutoff): {out}")
        self.assertLess(starts[0], cutoff - timedelta(seconds=2), f"um-run was called too close to the cutoff (host too slow for this case): {starts} {out}")
        self.assertEqual(p.returncode, 3, out)
        self.assertEqual(sorted(f.name for f in work.glob("*.json")), [], f"the probe's raw evidence was written after the hard cutoff: {out}")
        self.assertRegex(out, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=after-probe", out)
        self.assertNotRegex(out, r"(?m)^(QUIET|COOLDOWN_UNMET) mean=|^VENUE_QUIET_UNKNOWN ", out)

    def _seamed_quiet_tree(self, name: str, old: str, new: str) -> tuple[Path, Path]:
        text = QUIET.read_text(encoding="utf-8").replace("\r\n", "\n")
        self.assertEqual(text.count(old), 1, f"the seam anchor is one statement: {old!r}")
        root = self.case / f"fake-tree-{name}"
        dv = root / "dual-venue"
        quiet = copy_with_siblings(QUIET, dv, self.fake_job_runtime(text.replace(old, new)))
        (dv / "venues.json").write_bytes((QUIET.parent / "venues.json").read_bytes())
        (root / "um-run.ps1").write_text(self.FAKE_UMRUN, encoding="utf-8")
        (root / "fake-umrun-control.json").write_text(json.dumps({"steps": [{"samples": [1, 1, 1]}]}), encoding="utf-8")
        return quiet, root

    @staticmethod
    def _hold_until(until: datetime) -> str:
        return ("$wvqU = [DateTimeOffset]::Parse('" + until.isoformat() + "', [Globalization.CultureInfo]::InvariantCulture).UtcDateTime; "
                "$wvqMs = ($wvqU - [DateTime]::UtcNow).TotalMilliseconds; if ($wvqMs -gt 0) { Start-Sleep -Milliseconds ([int]$wvqMs) }")

    def test_r12_adv_915c99c5_a1_a_caller_suspended_during_the_write_preparation_starts_no_write_past_the_hard_cutoff(self) -> None:
        # adversary-915c99c5.json A1: the cutoff was asked BEFORE the statements that prepare each write (the job file's Join-Path, the raw file's Join-Path), so a caller suspended during
        # that preparation until past the cutoff started WriteAllText after it. The seam holds the caller right after the preparation, until 2 s past a cutoff 14 s out: the job file
        # (case job) / the raw evidence (case raw) is NOT written, the refusal is exit 3 and nothing is published (the job case submits nothing).
        cases = (
            ("job", '    $jobFile = Join-Path $WorkDir "$jobId.job.ps1"\n', r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=before-job-write", 0),
            ("raw", '$rawPath = Join-Path $WorkDir "$jobId.json"; ', r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=after-probe", 1),
        )
        for name, anchor, want_line, want_calls in cases:
            with self.subTest(case=name):
                cutoff = (datetime.now(timezone.utc) + timedelta(seconds=14)).replace(microsecond=0)
                hold = self._hold_until(cutoff + timedelta(seconds=2))
                quiet, root = self._seamed_quiet_tree(f"915c99c5-a1-{name}", anchor, anchor + ("    " if name == "job" else "") + hold + ("\n" if name == "job" else "; "))
                share = self.case / f"empty-share-915c99c5-{name}"
                (share / "inbox").mkdir(parents=True)
                (share / "running").mkdir()
                work = self.case / f"quiet-work-915c99c5-{name}"
                argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(work), "-AgentShare", str(share), "-AllowShareOverride",
                        "-MaxWaitSec", "240", "-MaxGateSec", "240", "-GatePollSec", "1", "-RecheckSec", "1", "-ReadAttempts", "1", "-ReadBackoffSec", "0", "-ForeignFloorProbes", "0",
                        "-HardCutoffUtc", utc_iso(cutoff)]
                p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                out, hung = self.run_reaped(p, 120)
                self.assertFalse(hung, out)
                self.assertEqual(p.returncode, 3, out)
                self.assertEqual(len(self.umrun_call_starts(root)), want_calls, out)
                self.assertEqual(sorted(f.name for f in work.glob("*.job.ps1" if name == "job" else "*.json")), [], f"a file was written after the hard cutoff: {out}")
                self.assertRegex(out, want_line, out)
                self.assertNotRegex(out, r"(?m)^(QUIET|COOLDOWN_UNMET) mean=|^VENUE_QUIET_UNKNOWN ", out)

    def test_r12_adv_915c99c5_a2_a_successful_ordinary_probe_is_read_under_strict_mode_with_or_without_a_hard_cutoff(self) -> None:
        # adversary-915c99c5.json A2: the ordinary (no hard cutoff) um-run result object had no .notStarted, and `$umRes.notStarted` throws under Set-StrictMode -Version 2 (which a caller's
        # scope hands to this script): the valid response was lost (probe-failed: note=...'notStarted' cannot be found). Every result object of the call carries .notStarted. The
        # script as a whole is not strict-mode clean (its v1 fake probe has no .cores), and that is not this finding: the rows assert that the um-run hand-off itself reads cleanly.
        import re
        # (1) the subject's own Invoke-UmRunByHardCutoff under strict mode: all three result shapes (completed, not started, timed out) carry every property the main loop reads
        for name, offset, worker, want in (("completed", "60", "{ 'ok' }", (False, False)), ("not-started", "-5", "{ 'ok' }", (True, False)), ("timed-out", "1", "{ Start-Sleep -Seconds 6; 'late' }", (False, True))):
            with self.subTest(case=f"unit-{name}"):
                script = (
                    "Set-StrictMode -Version 2\n" + self.lift("Test-HardCutoffPassed", "Invoke-UmRunByHardCutoff") + self.UMRUN_WAITS_STUB
                    + f"$hardCutoff = [DateTime]::UtcNow.AddSeconds({offset}); function Get-WaitNowUtc {{ [DateTime]::UtcNow }}\n"
                    f"$script:UmRunWorker = {worker}\n"
                    "$r = Invoke-UmRunByHardCutoff @()\n"
                    "ConvertTo-Json -Compress -InputObject ([ordered]@{ notStarted = $r.notStarted; timedOut = $r.timedOut; outCount = @($r.out).Count })\n"
                )
                out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
                self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
                got = json.loads(out.stdout.strip().splitlines()[-1])
                self.assertEqual((got["notStarted"], got["timedOut"]), want, got)
        # (2) the whole script under strict mode, a strict-safe fake um-run: the probe's PROBE line never carries a note about .notStarted, with or without a hard cutoff
        for name, extra in (("no-cutoff", []), ("hard-cutoff-ahead", ["-HardCutoffUtc", utc_iso(datetime.now(timezone.utc) + timedelta(seconds=300))])):
            with self.subTest(case=name):
                quiet, root = self.fake_umrun_tree(f"915c99c5-a2-{name}", [{"samples": [1, 1, 1]}])
                (root / "um-run.ps1").write_text(self.FAKE_UMRUN.replace("if ($step.stallUntilUtc)", "if ($step.PSObject.Properties['stallUntilUtc'])"), encoding="utf-8")
                share = self.case / f"empty-share-915c99c5-a2-{name}"
                (share / "inbox").mkdir(parents=True)
                (share / "running").mkdir()
                work = self.case / f"quiet-work-915c99c5-a2-{name}"
                args = ["-Venue", "bachelor", "-WorkDir", f"'{work}'", "-AgentShare", f"'{share}'", "-AllowShareOverride", "-MaxWaitSec", "240", "-MaxGateSec", "240", "-GatePollSec", "1",
                        "-ReadAttempts", "1", "-ReadBackoffSec", "0", "-ForeignFloorProbes", "0", *[f"'{e}'" if e.startswith("20") else e for e in extra]]
                r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", f"Set-StrictMode -Version 2; & '{quiet}' " + " ".join(args)],
                                   capture_output=True, text=True, timeout=120)
                text = r.stdout + r.stderr
                self.assertEqual(len(self.umrun_call_starts(root)), 1, text)
                self.assertNotIn("notStarted", text, f"the um-run result was read with a property it does not carry: {text}")
                self.assertNotRegex(text, r"probe-failed|no VENUE_QUIET line", text)
        src = QUIET.read_text(encoding="utf-8").replace("\r\n", "\n")
        fn = src[src.index("function Invoke-UmRunByHardCutoff"):]
        fn = fn[:fn.index("\n}\n") + 3]
        self.assertEqual(len(re.findall(r"\[pscustomobject\]@\{ timedOut = ", fn)), 3, fn)
        self.assertEqual(len(re.findall(r"\[pscustomobject\]@\{ timedOut = \$(?:true|false); notStarted = ", fn)), 3, "a result object of Invoke-UmRunByHardCutoff has no .notStarted")
        self.assertIn("[pscustomobject]@{ timedOut = $false; notStarted = $false; out = @(& $script:UmRunWorker @umArgs) }", src)

    def test_r12_adv_23f9e1d1_class_every_new_step_asks_the_cutoff_first_in_source_order(self) -> None:
        # the class pinned in source order (the behaviour rows above fail first; this keeps a later edit from moving a step back in front of its ask)
        import re
        src = QUIET.read_text(encoding="utf-8").replace("\r\n", "\n")

        def body(name: str) -> str:
            i = src.index(f"function {name}")
            return src[i:src.index("\n}\n", i) + 3]

        self.assertRegex(src, r"(?m)^function Test-HardCutoffPassed \{ \$null -ne \$hardCutoff -and \(Get-WaitNowUtc\) -ge \$hardCutoff \}$")
        # (a) the cutoff is parsed before the work dir exists, and asked immediately before it is created
        mk = src.index("New-Item -ItemType Directory -Force -Path $WorkDir")
        self.assertEqual(src.count("New-Item -ItemType Directory -Force -Path $WorkDir"), 1)
        self.assertGreater(mk, src.index("$hardCutoff = $hco.UtcDateTime"), "the work dir is created before the hard cutoff is parsed")
        self.assertGreater(mk, src.index("$hardCutoff = $hts"), "the work dir is created before the counter cutoff is read")
        self.assertRegex(src[:mk].rstrip().splitlines()[-1], r"^if \(Test-HardCutoffPassed\) \{ Write-GateRefusal \".*phase=startup.*\"; exit 3 \}$", "the creation is not directly behind the cutoff ask")
        # (b) Get-GateCount asks before each of its share operations
        gc = body("Get-GateCount")
        ops = [m.start() for m in re.finditer(r"(Test-Path|Get-ChildItem) -LiteralPath", gc)]
        asks = [m.start() for m in re.finditer(r"Test-HardCutoffPassed", gc)]
        self.assertEqual(len(ops), 4, gc)
        for o in ops:
            self.assertTrue(any(0 < o - a < 300 for a in asks), f"a share operation in Get-GateCount has no cutoff ask just before it: {gc[o - 80:o + 40]!r}")
        # (c) each runspace is asked after its preparation and immediately before BeginInvoke
        for fn in ("Add-GateLogLineByHardCutoff", "Invoke-UmRunByHardCutoff"):
            b = body(fn)
            self.assertEqual(b.count("BeginInvoke()"), 1, b)
            at = b.index("BeginInvoke()")
            # LEGS-2 r2 (sol r1 B1): the um-run launch asks the cutoff and computes its waits fresh in one statement, then hands them over (in memory) and launches
            near = 160 if fn == "Add-GateLogLineByHardCutoff" else 480
            self.assertTrue(0 < at - b.rindex("Test-HardCutoffPassed", 0, at) < near, f"{fn}: the cutoff is not asked immediately before the launch")
            if fn == "Invoke-UmRunByHardCutoff":
                self.assertLess(b.rindex("Test-HardCutoffPassed", 0, at), b.rindex("Get-UmRunProbeWaits", 0, at), "the waits are not computed after the cutoff ask")
                self.assertGreater(b.rindex("Get-UmRunProbeWaits", 0, at), b.index("AddArgument"), "the launch waits are computed before the runspace preparation")
            self.assertGreater(b.index("Test-HardCutoffPassed"), b.index("AddScript"), f"{fn}: the ask is before the runspace preparation")
        # (d) the raw-evidence write and the job-file write are asked AFTER their path preparation (adversary-915c99c5.json A1), immediately before the write
        raw = src.index('$rawPath = Join-Path $WorkDir')
        raw_line = src[raw:src.index("\n", raw)]
        self.assertRegex(raw_line, r'^\$rawPath = Join-Path \$WorkDir "\$jobId\.json"; if \(Test-HardCutoffPassed\) \{ throw [^}]*\}; \[IO\.File\]::WriteAllText\(\$rawPath,')
        job = src.index('    $jobFile = Join-Path $WorkDir "$jobId.job.ps1"\n')
        after = src[job:src.index("[IO.File]::WriteAllText($jobFile, $probeText", job)]
        self.assertIn("if (Test-HardCutoffPassed) {", after)
        self.assertIn("phase=before-job-write", after)

    def test_r11_sol_s2_a_job_file_write_that_blocks_past_the_hard_cutoff_ends_exit_3_and_submits_nothing(self) -> None:
        # sol S2 on b73beafc, NARROWED by the hub: the hard-cutoff contract is "no new step starts after the cutoff; a synchronous share I/O step already in flight finishes, and the
        # refusal follows it with exit 3". The seam blocks the job-file write (a UNC -WorkDir) from before the cutoff until 5 s past it: the caller waits for the write (it is not
        # claimed bounded), then refuses GATE_CUTOFF phase=before-submit, exit 3, with um-run never called and no reading published. A pin: b73beafc already held exit 3 here.
        write = "    [IO.File]::WriteAllText($jobFile, $probeText, [Text.UTF8Encoding]::new($false))\n"
        text = QUIET.read_text(encoding="utf-8").replace("\r\n", "\n")
        self.assertEqual(text.count(write), 1, "the job-file write is one statement")
        cutoff = (datetime.now(timezone.utc) + timedelta(seconds=12)).replace(microsecond=0)
        until = cutoff + timedelta(seconds=5)
        seam = ("    $wvqWriteUntil = [DateTimeOffset]::Parse('" + until.isoformat() + "', [Globalization.CultureInfo]::InvariantCulture).UtcDateTime\n"
                "    $wvqMs = ($wvqWriteUntil - [DateTime]::UtcNow).TotalMilliseconds; if ($wvqMs -gt 0) { Start-Sleep -Milliseconds ([int]$wvqMs) }\n")
        root = self.case / "fake-tree-r11-s2"
        dv = root / "dual-venue"
        quiet = copy_with_siblings(QUIET, dv, self.fake_job_runtime(text.replace(write, seam + write)))
        (dv / "venues.json").write_bytes((QUIET.parent / "venues.json").read_bytes())
        (root / "um-run.ps1").write_text(self.FAKE_UMRUN, encoding="utf-8")
        (root / "fake-umrun-control.json").write_text(json.dumps({"steps": [{"samples": [1, 1, 1]}]}), encoding="utf-8")
        share = self.case / "empty-share-r11-s2"
        (share / "inbox").mkdir(parents=True)
        (share / "running").mkdir()
        argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(self.case / "quiet-work-r11-s2"),
                "-AgentShare", str(share), "-AllowShareOverride", "-MaxWaitSec", "240", "-MaxGateSec", "240", "-GatePollSec", "1", "-RecheckSec", "1",
                "-ReadAttempts", "1", "-ReadBackoffSec", "0", "-ForeignFloorProbes", "0", "-HardCutoffUtc", utc_iso(cutoff)]
        p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        out, hung = self.run_reaped(p, 120)
        ended = datetime.now(timezone.utc)
        self.assertFalse(hung, out)
        self.assertEqual(p.returncode, 3, out)
        self.assertRegex(out, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=before-submit job=venue-quiet-probe-\S+ \(written, not submitted\)", out)
        self.assertEqual(self.umrun_call_starts(root), [], f"a probe was submitted after a job-file write that ended past the hard cutoff: {out}")
        self.assertEqual(sorted(q.name for q in (share / "inbox").iterdir()), [], out)
        self.assertNotRegex(out, r"(?m)^(QUIET|COOLDOWN_UNMET) mean=|^VENUE_QUIET_UNKNOWN ", out)
        self.assertGreaterEqual(ended, until, "the seam's write must have run to its end (past the cutoff) for this to be S2's case")
        self.assertLess(ended, until + timedelta(seconds=8), f"the refusal did not follow the in-flight write promptly: ended {ended.isoformat()} write ended {until.isoformat()}")

    def test_adversary_84291577_a1_an_um_run_that_stalls_past_the_hard_cutoff_does_not_hold_the_caller(self) -> None:
        # adversary-84291577.json A1: the cut waits bound um-run's own polling, not a stall inside it (a 30 s share-root read) nor its wall-clock deadlines, so the synchronous call held
        # the caller past the cutoff. The fake um-run here is called before the cutoff (its own call log says so) and then stalls until 30 s past it. The caller must return within a few
        # seconds of the cutoff with GATE_CUTOFF phase=um-run-waits, exit 3, and no verdict; the control (cutoff well after the same stall) still publishes QUIET.
        for name, cutoff_sec, stall_after_cutoff, want_exit in (("stall-past-cutoff", 14, 30, 3), ("control-cutoff-ahead", 60, -50, 0)):
            with self.subTest(case=name):
                share = self.case / f"empty-share-84291577-{name}"
                (share / "inbox").mkdir(parents=True)
                (share / "running").mkdir()
                cutoff = (datetime.now(timezone.utc) + timedelta(seconds=cutoff_sec)).replace(microsecond=0)
                quiet, root = self.fake_umrun_tree(f"84291577-{name}", [{"samples": [1, 1, 1], "stallUntilUtc": (cutoff + timedelta(seconds=stall_after_cutoff)).isoformat()}])
                argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(self.case / f"quiet-work-84291577-{name}"),
                        "-AgentShare", str(share), "-AllowShareOverride", "-MaxWaitSec", "240", "-MaxGateSec", "240", "-GatePollSec", "1", "-RecheckSec", "1",
                        "-ReadAttempts", "1", "-ReadBackoffSec", "0", "-ForeignFloorProbes", "0", "-HardCutoffUtc", utc_iso(cutoff)]
                p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                text, hung = self.run_reaped(p, 120)
                ended = datetime.now(timezone.utc)
                self.assertFalse(hung, text)
                starts = self.umrun_call_starts(root)
                self.assertEqual(len(starts), 1, f"exactly one probe must have been submitted: {text}")
                self.assertLess(starts[0], cutoff - timedelta(seconds=2), f"um-run was called too close to the cutoff (host too slow for this case): {starts} {text}")
                self.assertEqual(p.returncode, want_exit, text)
                if want_exit == 0:
                    self.assertRegex(text, r"(?m)^QUIET mean=1\.0% ", text)
                    self.assertNotIn("GATE_CUTOFF", text)
                    continue
                self.assertLess(ended, cutoff + timedelta(seconds=8), f"the caller was held past the hard cutoff by a stalled um-run: ended {ended.isoformat()} cutoff {cutoff.isoformat()} {text}")
                self.assertRegex(text, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=um-run-waits job=venue-quiet-probe-\S+ \(submitted, not answered by the cutoff\)", text)
                self.assertNotRegex(text, r"(?m)^(QUIET|COOLDOWN_UNMET) mean=|^VENUE_QUIET_UNKNOWN ", text)

    def test_adversary_bab29ded_a1_the_um_run_cutoff_report_is_not_held_by_a_stalled_gate_log_append(self) -> None:
        # adversary-bab29ded.json A1: at the cutoff Invoke-UmRunByHardCutoff returned, but its GATE_CUTOFF report went through Write-Gate, whose -GateLog append can stall (a UNC log) or
        # throw, holding the caller past the cutoff or losing exit 3. The seam stalls Write-Gate's append for any GATE_CUTOFF line until 30 s past the cutoff, and um-run stalls past
        # it too: the caller still returns within 8 s of the cutoff, exit 3, the report on stdout.
        share = self.case / "empty-share-bab29ded-a1"
        (share / "inbox").mkdir(parents=True)
        (share / "running").mkdir()
        cutoff = (datetime.now(timezone.utc) + timedelta(seconds=14)).replace(microsecond=0)
        quiet, root = self.stalled_log_tree("bab29ded-a1", [{"samples": [1, 1, 1], "stallUntilUtc": (cutoff + timedelta(seconds=30)).isoformat()}])
        work = self.case / "quiet-work-bab29ded-a1"
        work.mkdir()
        argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(work), "-GateLog", str(work / "gate.log"),
                "-AgentShare", str(share), "-AllowShareOverride", "-MaxWaitSec", "240", "-MaxGateSec", "240", "-GatePollSec", "1", "-RecheckSec", "1", "-ReadAttempts", "1",
                "-ReadBackoffSec", "0", "-ForeignFloorProbes", "0", "-HardCutoffUtc", utc_iso(cutoff)]
        p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                             env={**os.environ, "WVQ_STALL_PATTERN": r"^GATE_CUTOFF ", "WVQ_STALL_UNTIL": (cutoff + timedelta(seconds=30)).isoformat()})
        text, hung = self.run_reaped(p, 120)
        ended = datetime.now(timezone.utc)
        self.assertFalse(hung, text)
        starts = self.umrun_call_starts(root)
        self.assertEqual(len(starts), 1, f"exactly one probe must have been submitted: {text}")
        self.assertLess(starts[0], cutoff - timedelta(seconds=2), f"um-run was called too close to the cutoff (host too slow for this case): {starts} {text}")
        self.assertLess(ended, cutoff + timedelta(seconds=8), f"the cutoff report's log append held the caller past the hard cutoff: ended {ended.isoformat()} cutoff {cutoff.isoformat()} {text}")
        self.assertEqual(p.returncode, 3, text)
        self.assertRegex(text, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=um-run-waits job=venue-quiet-probe-\S+ \(submitted, not answered by the cutoff\)", text)
        self.assertNotRegex(text, r"(?m)^(QUIET|COOLDOWN_UNMET) mean=|^VENUE_QUIET_UNKNOWN ", text)

    def test_adversary_30a7d87c_a1_the_jobs_not_after_is_a_real_wall_instant_checked_against_an_exact_oracle(self) -> None:
        # adversary-30a7d87c.json A1: the job's notAfterUtc was $hardCutoff, an instant in the child's synthetic frame ($t0 plus the time since $t0Ts). A pause between the $t0Ts and $t0 reads
        # (10 s there) put the counter cutoff 10 s after its real wall instant, so the agent ran a job 5 s past the cutoff. Get-HardCutoffNotAfterUtc converts the counter cutoff on the wall clock
        # and counter read together, and returns the earlier of that and the caller's wall instant. Generated cases against an exact oracle (the earlier of the two candidates, clamped).
        import random
        from fractions import Fraction
        quiet = QUIET.read_text(encoding="utf-8")
        fn = quiet[quiet.index("function Get-HardCutoffNotAfterUtc"):]
        fn = fn[:fn.index("\n}\n") + 3]
        freq = 10_000_000
        base = datetime(2026, 11, 29, 12, 0, 0, tzinfo=timezone.utc)
        rng = random.Random(30)
        cases = [(None, 1_300_000_000, 0, 1_250_000_000)]   # the finding: counter cutoff 5 s ahead of the read, no wall instant -> 12:00:05Z, never the synthetic 12:00:15Z
        for _ in range(24):
            wall = rng.choice([None, rng.randint(-5, 400)])
            counter = rng.choice([0, rng.randint(1_000_000_000 - 50 * freq, 1_000_000_000 + 600 * freq)])
            if wall is None and counter == 0:
                counter = 1_000_000_000 + rng.randint(-3, 300) * freq
            cases.append((wall, counter, rng.randint(-30, 30), 1_000_000_000 + rng.randint(-20, 200) * freq))
        lines = []
        want = []
        for wall, counter, now_off, now_ts in cases:
            now = base + timedelta(seconds=now_off)
            wall_ps = "$null" if wall is None else f"([DateTime]::Parse('{utc_iso(base + timedelta(seconds=wall))}').ToUniversalTime())"
            lines.append(f"(Get-HardCutoffNotAfterUtc {wall_ps} {counter} ([DateTime]::Parse('{utc_iso(now)}').ToUniversalTime()) {now_ts} {freq}.0).ToString('o')")
            cands = []
            if wall is not None:
                cands.append(Fraction(wall))
            if counter > 0:
                cands.append(Fraction(now_off) + max(Fraction(-1), min(Fraction(31536000), Fraction(counter - now_ts, freq))))
            want.append(min(cands))
        script = fn + "\n" + "\n".join(lines)
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        got = [l for l in r.stdout.splitlines() if l.strip()]
        self.assertEqual(len(got), len(cases), r.stdout + r.stderr)
        for (wall, counter, now_off, now_ts), g, w in zip(cases, got, want):
            g_off = Fraction((datetime.fromisoformat(g.replace("Z", "+00:00").split(".")[0] + "+00:00") - base).total_seconds()) + Fraction(int((g.split(".")[1].rstrip("Z") + "0000000")[:7]), 10_000_000)
            self.assertLess(abs(g_off - w), Fraction(1, 1000), f"wall={wall} counter={counter} nowOff={now_off} nowTs={now_ts}: got {g}, oracle offset {float(w)} s")

    def test_r11_adv_d38e2ab8_a1_every_probe_submission_is_behind_the_cutoff_check(self) -> None:
        # the class (A1's siblings :1602, :1605, :1608): the cutoff is asked right after the gate's CLEAR (before the job file is written) and again as the last statement before
        # um-run is called, so a stalled job-file write (a UNC -WorkDir) cannot carry a submission past it; a busy probe already measured ends on its own reading (break), none
        # measured yet ends exit 3. 7fdbd64d A1: the first probe of a gate CLEAR at its first read is not refused (GateWaited is set before every gate sleep, read or poll).
        import re
        src = QUIET.read_text(encoding="utf-8")
        gate = src[src.index("function Read-GateCounts"):src.index("$probeText = @'")]
        self.assertEqual(gate.count("$script:GateWaited = $true"), 2, "both gate sleeps (the read retry and the busy poll) must mark the gate as having waited")
        for sleep in ("if ($delay -gt 0) { Start-Sleep", "        Start-Sleep -Milliseconds"):
            self.assertLess(gate.index("$script:GateWaited = $true"), gate.index(sleep))
        loop = src[src.index("    Wait-QueueGate 'quiet-probe'"):]
        write_at = loop.index("[IO.File]::WriteAllText($jobFile")
        checks = [m.start() for m in re.finditer(re.escape("if (Test-WaitCutoffRefusesProbe) {"), loop)]
        self.assertTrue(any(c < write_at for c in checks), "no cutoff check between the gate's CLEAR and the job-file write")
        # BENCH-THERMAL-GATE-CPU-UNPACED-LEGS-1 r10 (hosted CI 46273499162; r9 pass 3, adversary-bab29ded.json A2, moved the call): um-run is called ONLY inside the top-level
        # $script:UmRunWorker literal, and the loop submits a probe at exactly two sites, the in-process worker call (no hard cutoff) and Invoke-UmRunByHardCutoff (with one), which
        # runs that literal's text on its own runspace. Each submission site sits after the job-file write AND after a cutoff check that follows it; a cutoff check moved after
        # either site, or a third site, fails here.
        self.assertEqual(src.count("& $umRun "), 1, "um-run has one call site: the worker literal")
        worker = src[src.index("$script:UmRunWorker = {"):]
        worker = worker[:worker.index("\n}\n") + 3]
        self.assertIn("& $umRun -ScriptPath $jobFile ", worker, "the one um-run call is inside the worker literal")
        self.assertEqual(src.count("& $script:UmRunWorker"), 1, "the worker runs in-process at one site")
        self.assertEqual(src.count("$script:UmRunWorker.ToString()"), 1, "the worker's text goes to one runspace")
        runner = src[src.index("function Invoke-UmRunByHardCutoff"):]
        runner = runner[:runner.index("\n}\n") + 3]
        self.assertIn("$script:UmRunWorker.ToString()", runner, "the runspace runs the worker literal")
        self.assertEqual(len(re.findall(r"Invoke-UmRunByHardCutoff\s+\$", src)), 1, "the runspace call has one site")
        sites = [loop.index("& $script:UmRunWorker @umArgs"), loop.index("Invoke-UmRunByHardCutoff $umArgs")]
        for site in sites:
            self.assertLess(write_at, site, "a probe is submitted before its job file is written")
            self.assertTrue(any(write_at < c < site for c in checks), f"no cutoff check between the job-file write and the submission at loop offset {site}")
        # and the hard cutoff's last ask (too little left for um-run's waits) sits between that check and both sites
        waits_at = loop.index("if ($null -eq $umWaits) {")
        self.assertTrue(any(write_at < c < waits_at for c in checks) and waits_at < min(sites), "the um-run waits refusal is not between the cutoff check and the submission")

    # ---------------------------------------------------------------- r12 (adversary-7fdbd64d.json A2): a um-run stall after the last cutoff check
    # The real Wait-VenueQuiet.ps1, copied with venues.json and its sibling modules, beside a FAKE um-run.ps1 (the script resolves '..\um-run.ps1' from its own folder). The
    # fake records when each call starts, then follows its control file: return a reading at once, or stall until a given wall instant past the caller's cutoff and then return
    # one. That is A2's input: the cutoff check passes before um-run is entered, um-run (a heartbeat Test-Path, a slow placement) takes the submission past the cutoff, and the
    # job is published. A waited-for probe whose reading arrives after the cutoff must not be published as the gate's measurement.
    FAKE_UMRUN = r"""
param([string]$ScriptPath, [string]$JobId, [string]$AgentShare, [int]$TimeoutSec, [int]$MaxQueueWaitSec, [int]$MaxClaimedWaitSec, [int]$MaxAdmissionWaitSec)
$c = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'fake-umrun-control.json')) | ConvertFrom-Json
$calls = Join-Path $PSScriptRoot 'fake-umrun-calls.txt'
$n = $(if (Test-Path -LiteralPath $calls) { @([IO.File]::ReadAllLines($calls)).Count } else { 0 }) + 1
[IO.File]::AppendAllText($calls, ('{0} {1}' -f $n, [DateTime]::UtcNow.ToString('o')) + "`n")
$step = @($c.steps)[[Math]::Min($n, @($c.steps).Count) - 1]
if ($step.stallUntilUtc) {
    $until = [DateTimeOffset]::Parse([string]$step.stallUntilUtc, [Globalization.CultureInfo]::InvariantCulture).UtcDateTime
    $ms = ($until - [DateTime]::UtcNow).TotalMilliseconds
    if ($ms -gt 0) { Start-Sleep -Milliseconds ([int]$ms) }
}
$probe = [ordered]@{ schema = 'mlv-app/venue-quiet-probe/v1'; host = 'BACHELOR'; samples = @($step.samples); top = @() } | ConvertTo-Json -Compress
[pscustomobject]@{ stdout = "VENUE_QUIET=$probe"; exitCode = 0 }
"""

    # BENCH-THERMAL-GATE-CPU-UNPACED-LEGS-1 r11 (key3 B1): Wait-VenueQuiet's $UmRunProbeRunSec is the MEASURED Bachelor probe runtime (102 s), and under it plus a queue second and
    # the slack nothing is submitted. The fake um-run below answers at once, so a copy that runs it gets the fake's own runtime (5 s), or every short-cutoff case would refuse its probe.
    FAKE_PROBE_RUN_SEC = 5

    def fake_job_runtime(self, text: str) -> str:
        import re
        new, n = re.subn(r"(?m)^\$UmRunProbeRunSec = \d+$", f"$UmRunProbeRunSec = {self.FAKE_PROBE_RUN_SEC}", text.replace("\r\n", "\n"))
        self.assertEqual(n, 1, "the probe runtime is one top-level assignment")
        # LEGS-2 r2: and its claimed grace (kept uncut with a hard cutoff) is the fake's too: it answers at once, so it needs none
        new, n = re.subn(r"(?m)^\$UmRunProbeGraceSec = \d+$", "$UmRunProbeGraceSec = 0", new)
        self.assertLessEqual(n, 1, "the probe grace is at most one top-level assignment")
        return new

    def fake_umrun_tree(self, name: str, steps: list[dict], measured_runtime: bool = False) -> tuple[Path, Path]:
        root = self.case / f"fake-tree-{name}"
        dv = root / "dual-venue"
        text = QUIET.read_text(encoding="utf-8").replace("\r\n", "\n")
        quiet = copy_with_siblings(QUIET, dv, text if measured_runtime else self.fake_job_runtime(text))
        (dv / "venues.json").write_bytes((QUIET.parent / "venues.json").read_bytes())
        (root / "um-run.ps1").write_text(self.FAKE_UMRUN, encoding="utf-8")
        (root / "fake-umrun-control.json").write_text(json.dumps({"steps": steps}), encoding="utf-8")
        return quiet, root

    @staticmethod
    def umrun_call_starts(root: Path) -> list[datetime]:
        calls = root / "fake-umrun-calls.txt"
        if not calls.exists():
            return []
        out = []
        for line in calls.read_text(encoding="utf-8").splitlines():
            stamp = line.split(" ", 1)[1].strip()
            out.append(datetime.fromisoformat(stamp[:26] + "+00:00") if "." in stamp else datetime.fromisoformat(stamp.replace("Z", "+00:00")))
        return out

    def test_r12_adv_7fdbd64d_a2_a_reprobe_whose_reading_arrives_past_the_cutoff_is_not_published(self) -> None:
        # A re-probe ($last set): the first probe reads BUSY at once, the re-probe is submitted BEFORE the cutoff (asserted from the fake's own call log, else this is not A2's
        # case) and its um-run stalls until 3 s past it, then answers QUIET. Before r12 that QUIET was published (exit 0, `QUIET mean=1.0%`): a waited-for reading taken after the
        # caller's end. Now: `GATE_CUTOFF ... phase=after-probe`, and the gate ends on the reading it already had (COOLDOWN_UNMET mean=50.0%, exit 0), as the before-write check does.
        for name in ("wait-until-utc", "wait-until-ts"):
            with self.subTest(cutoff=name):
                share = self.case / f"empty-share-a2-reprobe-{name}"
                (share / "inbox").mkdir(parents=True)
                (share / "running").mkdir()
                cutoff_sec = 15
                if name == "wait-until-ts":
                    hz = self.qpc_hz()
                    ts = self.qpc_now() + cutoff_sec * hz
                cutoff = datetime.now(timezone.utc) + timedelta(seconds=cutoff_sec)
                extra = ["-WaitUntilUtc", utc_iso(cutoff)] if name == "wait-until-utc" else ["-WaitUntilTs", str(ts)]
                if name == "wait-until-utc":
                    cutoff = cutoff.replace(microsecond=0)   # utc_iso truncates to whole seconds
                quiet, root = self.fake_umrun_tree(f"reprobe-{name}", [{"samples": [50, 50, 50]}, {"samples": [1, 1, 1], "stallUntilUtc": (cutoff + timedelta(seconds=3)).isoformat()}])
                argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(self.case / f"quiet-work-a2-{name}"),
                        "-AgentShare", str(share), "-AllowShareOverride", "-MaxWaitSec", "240", "-MaxGateSec", "240", "-GatePollSec", "1", "-RecheckSec", "1",
                        "-ReadAttempts", "1", "-ReadBackoffSec", "0", "-ForeignFloorProbes", "0", *extra]
                text, hung = self.run_reaped(subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True), 120)
                self.assertFalse(hung, text)
                starts = self.umrun_call_starts(root)
                self.assertGreaterEqual(len(starts), 2, f"the re-probe was never submitted: {text}")
                self.assertLess(starts[1], cutoff - timedelta(seconds=1), f"the re-probe started at or past the cutoff (host too slow for this case): {starts} {text}")
                self.assertNotRegex(text, r"(?m)^QUIET mean=", f"a re-probe reading that arrived past the cutoff was published: {text}")
                self.assertRegex(text, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=after-probe ", text)
                self.assertRegex(text, r"(?m)^COOLDOWN_UNMET mean=50\.0% ", text)

    def test_r12_adv_7fdbd64d_a2_a_first_probe_after_a_gate_wait_whose_reading_arrives_past_the_cutoff_is_gate_cutoff(self) -> None:
        # A2's own input: the gate polled a busy queue (GateWaited), the queue empties before the cutoff, the probe is submitted before it, and um-run stalls past it. Nothing
        # was measured before, so the end is GATE_CUTOFF, exit 3 (the lease batch's GATE_BUSY: the anchor stays, which is the earlier and so the safe side of the agent's clock).
        share = self.case / "busy-then-empty-a2"
        (share / "inbox").mkdir(parents=True)
        (share / "running").mkdir()
        queued = share / "inbox" / "someone-else.job.ps1"
        queued.write_text("# queued by another lane\n", encoding="utf-8")
        work = self.case / "quiet-work-a2-first"
        work.mkdir()
        log = work / "gate.log"
        cutoff = (datetime.now(timezone.utc) + timedelta(seconds=15)).replace(microsecond=0)
        quiet, root = self.fake_umrun_tree("first", [{"samples": [1, 1, 1], "stallUntilUtc": (cutoff + timedelta(seconds=3)).isoformat()}])
        argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(work), "-GateLog", str(log), "-AgentShare",
                str(share), "-AllowShareOverride", "-MaxWaitSec", "240", "-MaxGateSec", "240", "-GatePollSec", "1", "-ReadAttempts", "1", "-ReadBackoffSec", "0",
                "-WaitUntilUtc", utc_iso(cutoff)]
        p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        seen_busy = False
        t = time.monotonic()
        while time.monotonic() - t < 10 and p.poll() is None:
            if log.exists() and "queued=1 running=0" in log.read_text(encoding="utf-8", errors="replace"):
                seen_busy = True
                break
            time.sleep(0.1)
        queued.unlink()
        text, hung = self.run_reaped(p, 120)
        self.assertTrue(seen_busy, f"the gate never logged the busy read (host too slow for this case): {text}")
        self.assertFalse(hung, text)
        starts = self.umrun_call_starts(root)
        self.assertEqual(len(starts), 1, f"exactly one probe must have been submitted: {text}")
        self.assertLess(starts[0], cutoff - timedelta(seconds=1), f"the probe started at or past the cutoff (host too slow for this case): {starts} {text}")
        self.assertNotRegex(text, r"(?m)^QUIET mean=", f"a waited-for reading that arrived past the cutoff was published: {text}")
        self.assertEqual(p.returncode, 3, text)
        self.assertRegex(text, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=after-probe ", text)

    def test_r12_adv_7fdbd64d_a2_a_zero_wait_first_probe_is_published_even_when_it_ends_past_the_cutoff(self) -> None:
        # 7fdbd64d A1 kept: the first probe of a gate CLEAR at its first read is the caller's own dispatch, so its reading is published even when it arrives after the cutoff
        # (here the cutoff is already past at the start and um-run stalls a few seconds). QUIET, exit 0, no GATE_CUTOFF line.
        share = self.case / "empty-share-a2-zero"
        (share / "inbox").mkdir(parents=True)
        (share / "running").mkdir()
        quiet, root = self.fake_umrun_tree("zero", [{"samples": [1, 1, 1], "stallUntilUtc": (datetime.now(timezone.utc) + timedelta(seconds=6)).isoformat()}])
        argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(self.case / "quiet-work-a2-zero"),
                "-AgentShare", str(share), "-AllowShareOverride", "-MaxWaitSec", "0", "-MaxGateSec", "240", "-GatePollSec", "1", "-ReadAttempts", "1", "-ReadBackoffSec", "0",
                "-WaitUntilUtc", utc_iso(datetime.now(timezone.utc) - timedelta(seconds=1))]
        text, hung = self.run_reaped(subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True), 120)
        self.assertFalse(hung, text)
        self.assertEqual(len(self.umrun_call_starts(root)), 1, text)
        self.assertNotIn("GATE_CUTOFF", text)
        self.assertRegex(text, r"(?m)^QUIET mean=1\.0% ", text)

    # ---------------------------------------------------------------- r8 (adversary-0058c874.json A1): a log write that stalls AFTER the last cutoff ask
    # The hard cutoff was asked before the job file, before um-run and when the probe's answer came back, but nothing asked it after the PROBE / raw / percore log writes, so a stalled
    # -GateLog append (a UNC log) carried a verdict out past -HardCutoffUtc. The stall is injected into a COPY of the script (production never sets it): Write-Gate, after it has
    # printed a line that matches $env:WVQ_STALL_PATTERN, sleeps until $env:WVQ_STALL_UNTIL, as a blocked Add-Content would.
    STALL_ANCHOR = "function Write-Gate([string]$Line) {\n    Write-Output $Line\n"
    STALL_TEXT = ("    if ($env:WVQ_STALL_PATTERN -and $Line -match $env:WVQ_STALL_PATTERN) {\n"
                  "        $ms = ([DateTimeOffset]::Parse($env:WVQ_STALL_UNTIL, [Globalization.CultureInfo]::InvariantCulture).UtcDateTime - [DateTime]::UtcNow).TotalMilliseconds\n"
                  "        if ($ms -gt 0) { Start-Sleep -Milliseconds ([int]$ms) }\n"
                  "    }\n")

    def stalled_log_tree(self, name: str, steps: list[dict]) -> tuple[Path, Path]:
        text = QUIET.read_text(encoding="utf-8").replace("\r\n", "\n")
        self.assertEqual(text.count(self.STALL_ANCHOR), 1, "the stall seam anchors on Write-Gate's first statement")
        root = self.case / f"fake-tree-{name}"
        dv = root / "dual-venue"
        quiet = copy_with_siblings(QUIET, dv, self.fake_job_runtime(text.replace(self.STALL_ANCHOR, self.STALL_ANCHOR + self.STALL_TEXT)))
        (dv / "venues.json").write_bytes((QUIET.parent / "venues.json").read_bytes())
        (root / "um-run.ps1").write_text(self.FAKE_UMRUN, encoding="utf-8")
        (root / "fake-umrun-control.json").write_text(json.dumps({"steps": steps}), encoding="utf-8")
        return quiet, root

    def test_r8_adv_0058c874_a1_no_verdict_is_published_after_a_log_write_that_stalled_past_the_hard_cutoff(self) -> None:
        # A1's input: an empty queue, a valid probe answered BEFORE the cutoff (asserted from the fake's call log, else this is not A1's case), then the PROBE line's log write stalls past
        # -HardCutoffUtc. Before the fix the next statements published QUIET (waitedSec past the cutoff) and exited 0. Now every verdict exit asks the hard cutoff last:
        # GATE_CUTOFF phase=before-verdict, exit 3, and no QUIET / COOLDOWN_UNMET / VENUE_QUIET_UNKNOWN line. The sibling verdict exits (:1715 break, :1731 UNKNOWN, :1736 verdict)
        # and the sibling writes (the raw line :1713) are each a case; the control keeps the cutoff ahead of the same stall and still publishes.
        cases = (
            ("quiet-probe-line", [1, 1, 1], r"^PROBE ", 14, r"(?m)^QUIET mean=", 3),
            ("quiet-raw-line", [1, 1, 1], r"^  raw ", 14, r"(?m)^QUIET mean=", 3),
            ("unknown-probe-line", [1, 1], r"^PROBE ", 14, r"(?m)^VENUE_QUIET_UNKNOWN ", 3),
            ("busy-probe-line", [50, 50, 50], r"^PROBE ", 14, r"(?m)^COOLDOWN_UNMET mean=", 3),
            ("control-cutoff-ahead", [1, 1, 1], r"^PROBE ", 90, None, 0),
        )
        for name, samples, pattern, cutoff_sec, banned, want_exit in cases:
            with self.subTest(case=name):
                share = self.case / f"empty-share-a1-{name}"
                (share / "inbox").mkdir(parents=True)
                (share / "running").mkdir()
                cutoff = (datetime.now(timezone.utc) + timedelta(seconds=cutoff_sec)).replace(microsecond=0)
                stall_until = cutoff + timedelta(seconds=3) if banned else datetime.now(timezone.utc) + timedelta(seconds=6)
                quiet, root = self.stalled_log_tree(f"a1-{name}", [{"samples": samples}])
                work = self.case / f"quiet-work-a1-{name}"
                work.mkdir()
                argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(work), "-GateLog", str(work / "gate.log"),
                        "-AgentShare", str(share), "-AllowShareOverride", "-MaxWaitSec", "240", "-MaxGateSec", "240", "-GatePollSec", "1", "-RecheckSec", "1", "-ReadAttempts", "1",
                        "-ReadBackoffSec", "0", "-ForeignFloorProbes", "0", "-HardCutoffUtc", utc_iso(cutoff)]
                p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                     env={**os.environ, "WVQ_STALL_PATTERN": pattern, "WVQ_STALL_UNTIL": stall_until.isoformat()})
                text, hung = self.run_reaped(p, 120)
                self.assertFalse(hung, text)
                starts = self.umrun_call_starts(root)
                self.assertEqual(len(starts), 1, f"exactly one probe must have been submitted: {text}")
                self.assertLess(starts[0], cutoff - timedelta(seconds=2), f"the probe started too close to the cutoff (host too slow for this case): {starts} {text}")
                self.assertRegex(text, r"(?m)^PROBE venue-quiet-probe-", "the probe's log line was never written")
                if banned is None:
                    self.assertEqual(p.returncode, 0, text)
                    self.assertRegex(text, r"(?m)^QUIET mean=1\.0% ", text)
                    self.assertNotIn("GATE_CUTOFF", text)
                    continue
                self.assertNotRegex(text, banned, f"a verdict was published after a log write that stalled past the hard cutoff: {text}")
                self.assertRegex(text, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=before-verdict", text)
                self.assertEqual(p.returncode, want_exit, text)

    def test_r8_adv_0058c874_a1_the_hard_cutoff_is_the_last_statement_before_each_verdict_is_printed(self) -> None:
        # the class, pinned in order (the runtime cases above cannot reach the FOREIGN_FLOOR write): outside the probe loop, the hard cutoff is asked straight after the loop (before the
        # UNKNOWN verdict) and again after the FOREIGN_FLOOR log write, as the statement directly before the QUIET / COOLDOWN_UNMET line.
        src = QUIET.read_text(encoding="utf-8").replace("\r\n", "\n")
        tail = src[src.index("\n}\n# UNKNOWN is not a measured busy venue"):]
        ask = "Stop-AtHardCutoffBeforeVerdict"
        self.assertEqual(tail.count(ask), 2, tail)
        self.assertLess(tail.index(ask), tail.index("VENUE_QUIET_UNKNOWN mean=UNKNOWN"))
        self.assertLess(tail.index("FOREIGN_FLOOR owners="), tail.rindex(ask))
        self.assertTrue(tail[tail.rindex(ask):].lstrip().startswith(ask + "\nWrite-Gate \"$verdict mean="), tail[tail.rindex(ask):][:200])
        self.assertIn("function Stop-AtHardCutoffBeforeVerdict", src)

    # ---------------------------------------------------------------- r10 (adversary-656e2caf.json A1): a refusal line's -GateLog append
    # A hard-cutoff refusal with time still left (Wait-VenueQuiet.ps1 :1744, too little for um-run's waits) went through Write-Gate, whose synchronous Add-Content to -GateLog could
    # throw (another process holding the log with FileShare.None: the uncaught error ended the script with exit 1, which the batch reads as VENUE_QUIET_UNKNOWN, code 6, instead of the
    # typed exit 3) or stall (a network append: the caller held ~30 s past the cutoff). Siblings: the before-write / before-submit / after-probe / before-verdict GATE_CUTOFF lines and
    # GATE_BUSY. Two seams on a COPY of the script (production never sets them), in Write-Gate: WVQ_LOCK_AFTER opens the log with FileShare.None right after a matching line has been
    # appended (the finding's "after the initial GATE append, another process holds GateLog"), WVQ_LOCK_BEFORE right before a matching line's own append; the r8 stall seam
    # (WVQ_STALL_PATTERN / WVQ_STALL_UNTIL) models the slow append.
    LOCK_AFTER_ANCHOR = "    if ($GateLog) { $Line | Add-Content -LiteralPath $GateLog }\n"

    @staticmethod
    def lock_seam(env: str) -> str:
        return (f"    if ($env:{env} -and $GateLog -and $Line -match $env:{env} -and -not (Test-Path variable:script:WvqLock)) {{ $script:WvqLock = [IO.File]::Open($GateLog, "
                "[IO.FileMode]::OpenOrCreate, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None) }\n")

    # CI-FLAKE-VENUE-CLAIM-FIFO-TIMING-1: a third seam, in Get-GateCount after its last hard-cutoff ask (the listing is then a read already in flight): WVQ_READ_HOLD_PAST_SEC holds a
    # running\ read that starts before the hard cutoff until that many seconds past it, as a stalled runner holds one (hosted runs 46633831989 and 46398519393: the gate's last read
    # straddled the cutoff and the gate ended GATE_BUSY, not GATE_CUTOFF phase=gate-read).
    READ_HOLD_ANCHOR = "    if (Test-HardCutoffPassed) { return $null }\n    try {\n"
    READ_HOLD_SEAM = ("    if ($env:WVQ_READ_HOLD_PAST_SEC -and $null -ne $hardCutoff -and $Dir -like '*\\running') { $wvqLeft = ($hardCutoff - (Get-WaitNowUtc)).TotalSeconds; "
                      "if ($wvqLeft -gt 0) { Start-Sleep -Milliseconds ([int](($wvqLeft + [double]$env:WVQ_READ_HOLD_PAST_SEC) * 1000)) } }\n")

    def seamed_log_tree(self, name: str, steps: list[dict]) -> tuple[Path, Path]:
        text = QUIET.read_text(encoding="utf-8").replace("\r\n", "\n")
        self.assertEqual(text.count(self.STALL_ANCHOR), 1, "the stall seam anchors on Write-Gate's first statement")
        self.assertEqual(text.count(self.LOCK_AFTER_ANCHOR), 1, "the lock seam anchors on Write-Gate's append")
        text = text.replace(self.STALL_ANCHOR, self.STALL_ANCHOR + self.STALL_TEXT + self.lock_seam("WVQ_LOCK_BEFORE"))
        text = text.replace(self.LOCK_AFTER_ANCHOR, self.LOCK_AFTER_ANCHOR + self.lock_seam("WVQ_LOCK_AFTER"))
        self.assertEqual(text.count(self.READ_HOLD_ANCHOR), 1, "the read-hold seam anchors on Get-GateCount's last cutoff ask before its listing")
        text = text.replace(self.READ_HOLD_ANCHOR, self.READ_HOLD_ANCHOR + self.READ_HOLD_SEAM)
        root = self.case / f"fake-tree-{name}"
        dv = root / "dual-venue"
        quiet = copy_with_siblings(QUIET, dv, self.fake_job_runtime(text))
        (dv / "venues.json").write_bytes((QUIET.parent / "venues.json").read_bytes())
        (root / "um-run.ps1").write_text(self.FAKE_UMRUN, encoding="utf-8")
        (root / "fake-umrun-control.json").write_text(json.dumps({"steps": steps}), encoding="utf-8")
        return quiet, root

    def test_r10_adv_656e2caf_a1_a_refusal_keeps_exit_3_and_the_hard_cutoff_whatever_its_gate_log_does(self) -> None:
        # One row per shape. um-run-waits: an empty queue and a hard cutoff 9 s out, so the gate clears at once and the last ask before um-run finds under 10 s left (nothing is
        # submitted). gate-busy: a queue that stays busy, so the gate ends GATE_BUSY at its end (the hard cutoff, or -MaxGateSec with no cutoff at all). Each must exit 3 with its
        # refusal line on stdout, submit nothing, and (with a hard cutoff) return within 6 s of it. Before r10 the held rows exited 1 and the stalled rows ended ~30 s past the cutoff.
        um_line = r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=um-run-waits job=venue-quiet-probe-\S+ \(written, not submitted\)"
        busy_line = r"(?m)^GATE_BUSY quiet-probe waitedSec=\d+"
        # r11 pass 2 (adversary-6b6d0739.json A1): a busy gate polls up to the hard cutoff, and the share read after that poll no longer starts (no new step after the cutoff), so
        # the busy row with a cutoff ends on the gate's own cutoff refusal; still exit 3, still on stdout whatever the log does. The stall seam matches that line now.
        gate_read_line = r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=gate-read"
        # CI-FLAKE-VENUE-CLAIM-FIFO-TIMING-1: which of the two busy-gate refusals ends a 1 s poll depends on whether the runner finishes the last read before the cutoff (hosted runs
        # 46633831989, 46398519393: a read straddled it and the gate ended GATE_BUSY). Each busy row with a cutoff now COUNTS its reads: -GatePollSec 30 polls once, so the gate
        # makes exactly ONE share read, 20 s before the cutoff, and its next read is the refused one (gate-read); gate-busy-read-in-flight holds that one read until 1 s past the
        # cutoff (a stalled runner), so it ends GATE_BUSY, and still with one read (none STARTS past the cutoff).
        busy_cut_line = r"(?m)^GATE_BUSY quiet-probe waitedSec=\d+"
        cases = (
            # name, queue busy, hard cutoff seconds out (None: no cutoff, -MaxGateSec 3), -GatePollSec, seam env, the refusal line, GATE lines (None: not counted)
            ("um-run-waits-log-held", False, 9, 1, {"WVQ_LOCK_AFTER": r"^GATE quiet-probe "}, um_line, None),
            ("um-run-waits-append-stalls", False, 9, 1, {"WVQ_STALL_PATTERN": r"^GATE_CUTOFF "}, um_line, None),
            ("gate-busy-append-stalls", True, 20, 30, {"WVQ_STALL_PATTERN": r"^GATE_CUTOFF "}, gate_read_line, 1),
            ("gate-busy-read-in-flight-append-stalls", True, 20, 30, {"WVQ_STALL_PATTERN": r"^GATE_BUSY ", "WVQ_READ_HOLD_PAST_SEC": "1"}, busy_cut_line, 1),
            ("gate-busy-log-held-no-cutoff", True, None, 1, {"WVQ_LOCK_BEFORE": r"^GATE_BUSY "}, busy_line, None),
        )
        for name, busy, cutoff_sec, poll, env, want_line, want_gate_lines in cases:
            with self.subTest(case=name):
                share = self.case / f"share-656e2caf-{name}"
                (share / "inbox").mkdir(parents=True)
                (share / "running").mkdir()
                if busy:
                    (share / "inbox" / "someone-else.job.ps1").write_text("# queued by another lane\n", encoding="utf-8")
                quiet, root = self.seamed_log_tree(f"656e2caf-{name}", [{"samples": [1, 1, 1]}])
                work = self.case / f"quiet-work-656e2caf-{name}"
                work.mkdir()
                extra = ["-MaxGateSec", "240"]
                cutoff = None
                if cutoff_sec is not None:
                    cutoff = (datetime.now(timezone.utc) + timedelta(seconds=cutoff_sec)).replace(microsecond=0)
                    extra += ["-HardCutoffUtc", utc_iso(cutoff)]
                else:
                    extra = ["-MaxGateSec", "3"]
                seam_env = dict(env)
                if "WVQ_STALL_PATTERN" in seam_env:
                    seam_env["WVQ_STALL_UNTIL"] = (cutoff + timedelta(seconds=30)).isoformat()
                argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(work), "-GateLog", str(work / "gate.log"),
                        "-AgentShare", str(share), "-AllowShareOverride", "-MaxWaitSec", "240", "-GatePollSec", str(poll), "-RecheckSec", "1", "-ReadAttempts", "1",
                        "-ReadBackoffSec", "0", "-ForeignFloorProbes", "0", *extra]
                p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env={**os.environ, **seam_env})
                text, hung = self.run_reaped(p, 120)
                ended = datetime.now(timezone.utc)
                self.assertFalse(hung, text)
                self.assertEqual(self.umrun_call_starts(root), [], f"a probe was submitted: {text}")
                if not busy:
                    self.assertRegex(text, r"(?m)^GATE quiet-probe bachelor queued=0 running=0 ", f"the gate never cleared (host too slow for this case): {text}")
                    self.assertNotRegex(text, r"(?m)^GATE_CUTOFF .* phase=before-write", f"the cutoff passed before the gate cleared (host too slow for this case): {text}")
                self.assertEqual(p.returncode, 3, f"the refusal's gate-log append changed the typed exit 3: {text}")
                self.assertRegex(text, want_line, text)
                if want_gate_lines is not None:
                    self.assertEqual(len(re.findall(r"(?m)^GATE quiet-probe bachelor queued=", text)), want_gate_lines, f"the gate's share reads were not the counted ones: {text}")
                if cutoff is not None:
                    self.assertLess(ended, cutoff + timedelta(seconds=6), f"the refusal's gate-log append held the caller past the hard cutoff: ended {ended.isoformat()} cutoff {cutoff.isoformat()} {text}")
                self.assertNotRegex(text, r"(?m)^(QUIET|COOLDOWN_UNMET) mean=|^VENUE_QUIET_UNKNOWN ", text)

    # r10 pass 2 (adversary-fbf2a25e.json A1): not only the refusal lines: EVERY gate-log append (the gate's first GATE line, PROBE, raw, attr, ...) was synchronous, so one that
    # blocked (a network log) held the caller past the hard cutoff before any refusal could run. The seam stalls THE APPEND ITSELF for a matching line: inside the appender when the
    # script has one, else around Write-Gate's Add-Content (the 'before' shape).
    APPEND_STALL = ("if ($env:WVQ_APPEND_STALL_PATTERN -and $text -match $env:WVQ_APPEND_STALL_PATTERN) { $ms = ([DateTimeOffset]::Parse($env:WVQ_STALL_UNTIL, "
                    "[Globalization.CultureInfo]::InvariantCulture).UtcDateTime - [DateTime]::UtcNow).TotalMilliseconds; if ($ms -gt 0) { Start-Sleep -Milliseconds ([int]$ms) } }; ")
    APPENDER_ANCHOR = "$script:GateLogAppender = { param($path, $text) "

    def append_stall_tree(self, name: str, steps: list[dict]) -> tuple[Path, Path]:
        text = QUIET.read_text(encoding="utf-8").replace("\r\n", "\n")
        if self.APPENDER_ANCHOR in text:
            self.assertEqual(text.count(self.APPENDER_ANCHOR), 1)
            text = text.replace(self.APPENDER_ANCHOR, self.APPENDER_ANCHOR + self.APPEND_STALL)
        else:
            self.assertEqual(text.count(self.LOCK_AFTER_ANCHOR), 1)
            text = text.replace(self.LOCK_AFTER_ANCHOR, "    if ($GateLog) { $text = $Line; " + self.APPEND_STALL + "$Line | Add-Content -LiteralPath $GateLog }\n")
        root = self.case / f"fake-tree-{name}"
        dv = root / "dual-venue"
        quiet = copy_with_siblings(QUIET, dv, self.fake_job_runtime(text))
        (dv / "venues.json").write_bytes((QUIET.parent / "venues.json").read_bytes())
        (root / "um-run.ps1").write_text(self.FAKE_UMRUN, encoding="utf-8")
        (root / "fake-umrun-control.json").write_text(json.dumps({"steps": steps}), encoding="utf-8")
        return quiet, root

    def test_r10_adv_fbf2a25e_a1_no_gate_log_append_holds_the_caller_past_the_hard_cutoff(self) -> None:
        # first-gate-line: A1's own input (an empty queue, the gate's first GATE append blocks from the start until 30 s past a cutoff 3 s out). probe-line: a sibling (:1797), the
        # probe answered at once well before a cutoff 20 s out, then its PROBE append blocks past it. Each must return within 6 s of the cutoff, exit 3, no verdict published.
        cases = (("first-gate-line", 3, r"^GATE quiet-probe ", 0, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=before-write"),
                 ("probe-line", 20, r"^PROBE ", 1, r"(?m)^GATE_CUTOFF quiet-probe bachelor waitedSec=\d+ phase=before-verdict"))
        for name, cutoff_sec, pattern, want_calls, want_line in cases:
            with self.subTest(case=name):
                share = self.case / f"share-fbf2a25e-{name}"
                (share / "inbox").mkdir(parents=True)
                (share / "running").mkdir()
                quiet, root = self.append_stall_tree(f"fbf2a25e-{name}", [{"samples": [1, 1, 1]}])
                work = self.case / f"quiet-work-fbf2a25e-{name}"
                work.mkdir()
                cutoff = (datetime.now(timezone.utc) + timedelta(seconds=cutoff_sec)).replace(microsecond=0)
                argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(work), "-GateLog", str(work / "gate.log"),
                        "-AgentShare", str(share), "-AllowShareOverride", "-MaxWaitSec", "240", "-MaxGateSec", "240", "-GatePollSec", "1", "-RecheckSec", "1", "-ReadAttempts", "1",
                        "-ReadBackoffSec", "0", "-ForeignFloorProbes", "0", "-HardCutoffUtc", utc_iso(cutoff)]
                env = {**os.environ, "WVQ_APPEND_STALL_PATTERN": pattern, "WVQ_STALL_UNTIL": (cutoff + timedelta(seconds=30)).isoformat()}
                p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
                text, hung = self.run_reaped(p, 120)
                ended = datetime.now(timezone.utc)
                self.assertFalse(hung, text)
                self.assertEqual(len(self.umrun_call_starts(root)), want_calls, text)
                self.assertLess(ended, cutoff + timedelta(seconds=6), f"a gate-log append held the caller past the hard cutoff: ended {ended.isoformat()} cutoff {cutoff.isoformat()} {text}")
                self.assertEqual(p.returncode, 3, text)
                self.assertRegex(text, want_line, text)
                self.assertNotRegex(text, r"(?m)^(QUIET|COOLDOWN_UNMET) mean=|^VENUE_QUIET_UNKNOWN ", text)

    def test_r10_adv_656e2caf_a1_sibling_an_unreadable_share_keeps_exit_4_whatever_its_gate_log_does(self) -> None:
        # the typed exit-4 refusal (GATE_UNREADABLE then DECISION UNKNOWN): the log is taken with FileShare.None right before the GATE_UNREADABLE append, with no cutoff (the
        # best-effort append: the line is printed, its append fails, and so does DECISION UNKNOWN's) and with a hard cutoff 30 s out (stdout only: no append is tried). At
        # 656e2caf the held append (Write-Gate, :445) ended the script with exit 1. Both keep exit 4 and both lines on stdout.
        for name, env, extra in (("held-at-unreadable-no-cutoff", {"WVQ_LOCK_BEFORE": r"^GATE_UNREADABLE "}, []),
                                 ("held-at-unreadable-hard-cutoff", {"WVQ_LOCK_BEFORE": r"^GATE_UNREADABLE "},
                                  ["-HardCutoffUtc", utc_iso((datetime.now(timezone.utc) + timedelta(seconds=30)).replace(microsecond=0))])):
            with self.subTest(case=name):
                quiet, root = self.seamed_log_tree(f"656e2caf-{name}", [{"samples": [1, 1, 1]}])
                work = self.case / f"quiet-work-656e2caf-{name}"
                work.mkdir()
                argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(quiet), "-Venue", "bachelor", "-WorkDir", str(work), "-GateLog", str(work / "gate.log"),
                        "-AgentShare", str(self.case / f"no-such-share-{name}"), "-AllowShareOverride", "-MaxWaitSec", "240", "-ReadAttempts", "1", "-ReadBackoffSec", "0", *extra]
                p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env={**os.environ, **env})
                text, hung = self.run_reaped(p, 120)
                self.assertFalse(hung, text)
                self.assertEqual(self.umrun_call_starts(root), [], text)
                self.assertEqual(p.returncode, 4, f"the refusal's gate-log append changed the typed exit 4: {text}")
                self.assertRegex(text, r"(?m)^GATE_UNREADABLE quiet-probe bachelor ", text)
                self.assertRegex(text, r"(?m)^DECISION UNKNOWN mean=UNKNOWN", text)

    def test_r10_adv_656e2caf_a1_every_refusal_line_has_one_writer_that_never_appends_under_a_hard_cutoff(self) -> None:
        # the class (A1's siblings :420, :1729, :1734, :1773, and GATE_BUSY in Wait-QueueGate): every GATE_BUSY / GATE_CUTOFF line the script prints goes through Write-GateRefusal,
        # whose hard-cutoff branch writes stdout only and returns before any append, and whose other branch cannot let an append error out of it
        import re
        src = QUIET.read_text(encoding="utf-8").replace("\r\n", "\n")
        start = src.index("$probeText = @'")
        outside = src[:start] + src[src.index("\n'@", start):]
        writers = re.findall(r"([\w-]+)\s+\"(?:GATE_BUSY|GATE_CUTOFF) ", outside)
        self.assertGreaterEqual(len(writers), 6, writers)
        self.assertEqual(set(writers), {"Write-GateRefusal"}, f"a refusal line is written by something other than Write-GateRefusal: {writers}")
        # the other typed refusals (exit 4: GATE_UNREADABLE then DECISION UNKNOWN; exit 5: HOST_MISMATCH) have the same writer
        typed = re.findall(r"([\w-]+)\s+[\"'](GATE_UNREADABLE|DECISION UNKNOWN|HOST_MISMATCH) ", outside)
        self.assertEqual(sorted(k for _, k in typed), ["DECISION UNKNOWN", "GATE_UNREADABLE", "HOST_MISMATCH"], typed)
        self.assertEqual({w for w, _ in typed}, {"Write-GateRefusal"}, f"a typed refusal is written by something other than Write-GateRefusal: {typed}")
        for phase in ("phase=before-write", "phase=before-submit", "phase=after-probe", "phase=before-verdict", "phase=um-run-waits"):
            self.assertIn(phase, outside)
        fn = src[src.index("function Write-GateRefusal"):]
        fn = fn[:fn.index("\n}\n") + 3]
        body = fn.splitlines()[1:-1]
        self.assertTrue(body[0].strip().startswith("if ($null -ne $hardCutoff -or -not $GateLog) {"), fn)
        self.assertIn("Write-Output $Line", body[0])
        self.assertTrue(body[0].rstrip().endswith("return }"), fn)
        self.assertNotRegex(body[0], r"Add-Content|Write-Gate\b|AppendAll|Out-File|Set-Content", fn)
        self.assertEqual(len(body), 2, fn)
        self.assertRegex(body[1], r"^\s*try \{ Write-Gate \$Line \} catch \{", fn)
        # the um-run cutoff report's -PastCutoff branch exits 3 itself, after the same writer
        um = src[src.index("function Write-UmRunWaitsCutoff"):]
        um = um[:um.index("\n}\n") + 3]
        self.assertNotRegex(um, r"(?m)^\s*Write-Gate\b|\bWrite-Gate \"", um)
        self.assertIn("exit 3", um)

    def test_r6_adv_a3_no_wait_in_the_probe_script_reads_a_local_clock(self) -> None:
        # the class (A3's siblings :277, :278, :289, :306, :1628): outside the probe job's own text, the script reads no local clock (Get-Date, [DateTime]::Now, LocalDateTime,
        # ToLocalTime), so no deadline, gate end, retry check or recheck can compare local DateTimes again
        src = QUIET.read_text(encoding="utf-8")
        start = src.index("$probeText = @'")
        outside = src[:start] + src[src.index("\n'@", start):]
        import re
        self.assertEqual(re.findall(r"(?i)Get-Date|\[DateTime\]::Now\b|\.LocalDateTime\b|ToLocalTime\(", outside), [])

    def test_the_contract_is_documented_in_both_headers(self) -> None:
        mod = MODULE.read_text(encoding="utf-8")
        run = RUNNER.read_text(encoding="utf-8")
        for needle in ("TICKET QUEUE (VENUE-CLAIM-FIFO-1)", "BACK-COMPAT", "Ticketing orders ONLY ticket holders", "IO.FileMode]::CreateNew"):
            self.assertIn(needle, mod)
        for needle in ("2b. FIFO (VENUE-CLAIM-FIFO-1)", "-NoTicket", "-ClaimStatus", "-TicketPollSec", "-TicketKeepMax", "-ProbeAdmissionWaitSec"):
            self.assertIn(needle, run)
        for f in (RUNNER, MODULE):
            self.assertTrue(all(b < 128 for b in f.read_bytes()), f"{f.name} is not ASCII")


LEASE_RUNNER = DV / "Invoke-VenueLeaseBatch.ps1"


@requires_windows_pwsh
class VenueLeaseBatchFifoTests(unittest.TestCase):
    """VENUE-FIFO-TICKET-BEFORE-PRECLAIM-1 r2: a lease batch (Invoke-VenueLeaseBatch.ps1) joins the venue's line like a chain does.

    THE 2026-11-20 OVERTAKE, simulated: LJ92 r8 had waited for the Bachelor claim since 08:17:03Z (CLAIM_HELD on a 30 s poll); PLAYBACK-BASELINE-RANGE-1 r3's second batch
    first asked at 09:01:53Z, and when BENCH-CLOCKS r5 released at 09:24:54Z its poll landed inside the 16 s the claim was free (taken 09:25:10Z) and LJ92 r8's did not: it ended
    DEADLINE claim-held with 0 of 3 legs run. Lease batches took no ticket (Request-VenueClaim without -UseTicket), so nothing ordered them.
      * the process case: a foreign claim stands; batch A (a 5 s poll) is waiting; batch B (a 1 s poll) arrives later; the claim frees. A must take it first.
      * the readiness case (module): a ticket whose holder is in a not-ready wait (phase 'cooldown') never blocks a ready waiter behind it, and keeps its place
        (when its holder turns ready it is again ahead of every later arrival).
    """

    @classmethod
    def setUpClass(cls) -> None:
        from tools.repo_hygiene import test_venue_lease_batch as lease
        cls.lease = lease
        cls.tmp = Path(tempfile.mkdtemp(prefix="venue-lease-fifo-"))
        for name, text in (("fake-quiet.ps1", lease.FAKE_QUIET), ("fake-umrun.ps1", lease.FAKE_UMRUN), ("fake-leg.ps1", lease.FAKE_LEG)):
            (cls.tmp / name).write_text(text, encoding="utf-8")
        cls.spec = cls.tmp / "fx-a.json"
        cls.spec.write_text(json.dumps({"schema": "mlv-app/dual-venue-leg/v1", "card": "TEST-CARD", "legId": "fx-a", "backends": ["cpu", "cuda"], "scaleFactor": 1}), encoding="utf-8")

    @classmethod
    def tearDownClass(cls) -> None:
        import shutil
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def setUp(self) -> None:
        self.case = Path(tempfile.mkdtemp(prefix="case-", dir=self.tmp))
        self.claims = self.case / "claims"
        self.claim_path = self.claims / "bachelor.claim.json"
        self.ticket_dir = self.claims / "bachelor.tickets"
        self._children: list[subprocess.Popen] = []
        self._own_lock, self._closed = threading.Lock(), False

    def tearDown(self) -> None:
        with self._own_lock:   # adversary e5e14112 A05: a launch that returns after this point is stopped by own(), never left running
            self._closed = True
        problems = stop_children(self._children)   # adversary c7c28256 A8: every child visited, every wait bounded
        if problems:
            raise AssertionError(f"children not stopped: {problems}")

    def own(self, p) -> None:
        """Take ownership of a started child the moment it exists (launch_by calls this from the launch itself: adversary e5e14112 A06, a log close that raised lost the child).
        A child that comes back after tearDown (a launch given up at its deadline that returned later: A05) is stopped here at once."""
        with self._own_lock:
            if not self._closed:
                self._children.append(p)
                return
        problems = stop_children([p])
        if problems:   # adversary 97fbcc38 A4: a late child that could not be stopped is reported to whoever is still waiting on the launch, never discarded
            import sys   # adversary a407c540 A3: and to the test's stderr, which nothing can swallow (a launch given up at its deadline no longer reads its result)
            print(f"FIFO_RACE_ORPHAN a child started after tearDown could not be stopped: {problems}", file=sys.stderr)
            raise AssertionError(f"a child started after tearDown could not be stopped: {problems}")

    def sleeper(self) -> subprocess.Popen:
        # r8: a live process of its own for a ticket owner that is not the scenario's pwsh (the same helper as VenueClaimFifoTests.sleeper)
        p = subprocess.Popen([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", "Start-Sleep -Seconds 120"])
        self._children.append(p)
        time.sleep(1.0)
        return p

    @staticmethod
    def import_line(module: Path, sha256: str | None = None) -> str:
        """The Import-Module line of a scenario. With sha256 (adversary c6d64879 A4, 973451be A5) the child opens the file DENYING every writer, renamer and deleter, hashes the
        bytes it read through that handle, and imports while it still holds it: the bytes imported are the bytes hashed, and both are the parent's checked bytes."""
        q = VenueLeaseBatchFifoTests.psq(module)   # adversary e5e14112 A14: a quote in the path never ends the literal
        if not sha256:
            return f"Import-Module {q} -Force -DisableNameChecking\n"
        return (f"$fifoModHandle = [IO.File]::Open({q}, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)\n"
                "try {\n"
                "    $fifoModBytes = [byte[]]::new($fifoModHandle.Length); $fifoModRead = 0\n"
                "    while ($fifoModRead -lt $fifoModBytes.Length) { $n = $fifoModHandle.Read($fifoModBytes, $fifoModRead, $fifoModBytes.Length - $fifoModRead); if ($n -le 0) { break }; $fifoModRead += $n }\n"
                f"    if ([Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($fifoModBytes)) -cne '{sha256.upper()}') {{ throw ('FIFO_RACE_MODULE ' + {q} + ' is not the copy that was checked') }}\n"
                f"    Import-Module {q} -Force -DisableNameChecking\n"
                "} finally { $fifoModHandle.Dispose() }\n")

    @staticmethod
    def last_json(stdout: str, what: str) -> dict:
        """The JSON object on a child's last non-blank stdout line; a child with no output is a test failure that keeps its output (adversary 973451be A7), never an IndexError."""
        lines = [l for l in stdout.splitlines() if l.strip()]
        if not lines:
            raise AssertionError(f"{what} wrote no result line")
        try:   # adversary c7c28256 A9: a malformed line or a wrong JSON root keeps the child's diagnostics, never a bare JSONDecodeError or a later KeyError/TypeError
            v = json.loads(lines[-1])
        except ValueError as exc:
            raise AssertionError(f"{what} wrote no JSON result line ({exc}): {lines[-1]!r}") from None
        if not isinstance(v, dict):
            raise AssertionError(f"{what} wrote a JSON {type(v).__name__}, not an object: {lines[-1]!r}")
        return v

    run_by = staticmethod(run_by)   # the module's deadline runner (adversary e5e14112 A07: a value that ENDED at or past the deadline is refused)

    @classmethod
    def launch_by(cls, clock, deadline: float, open_logs, popen, own, run=None):
        """Open the child's logs (bounded by the deadline: adversary c7c28256 A7), then start it only while the deadline has not passed (A6). Adversary e5e14112 A05: the launch
        ITSELF runs by the deadline too (through run, run_by by default): a Popen that returns at or past it, or never, is a TimeoutError. A06: the child is handed to own() the
        moment Popen returns, before any log is closed, so a close that raises (or a launch that came back late) never loses a started child; every log gets its close, and
        the first close error is raised only once the child is owned."""
        run = run or cls.run_by
        logs = run(open_logs, clock, deadline)
        started = [False]
        def start():
            started[0] = True
            errors, child = [], None
            try:
                if clock() >= deadline:
                    raise TimeoutError("the deadline passed before the child was started")
                child = popen(*logs)
                own(child)
            finally:
                for f in logs:
                    try:
                        f.close()
                    except OSError as exc:
                        errors.append(exc)
            if errors:
                raise errors[0]
            return child
        try:
            return run(start, clock, deadline)
        finally:
            if not started[0]:   # the launch never ran (the deadline passed first): its logs are closed here
                for f in logs:
                    try:
                        f.close()
                    except OSError:
                        pass

    def scenario(self, script: str, module: Path | None = None, sha256: str | None = None) -> Path:
        f = self.case / f"scenario-{len(list(self.case.glob('scenario-*.ps1')))}.ps1"
        f.write_text(f"$ErrorActionPreference = 'Stop'\n{self.import_line(module or MODULE, sha256)}$d = {self.psq(self.claims)}\n{script}\n", encoding="utf-8")
        return f

    def ps(self, script: str, module: Path | None = None, timeout: float = 120) -> dict:
        f = self.scenario(script, module)
        try:   # adversary c6d64879 A3 (sibling): every run has an outer bound, and a run past it is a test FAILURE (subprocess.run kills the child on the timeout)
            r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(f)], capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired as exc:
            self.fail(f"scenario {f.name} did not end within {timeout} s:\n{exc.stdout}\n{exc.stderr}")
        if r.returncode != 0:
            raise AssertionError(f"scenario failed ({r.returncode}):\n{r.stdout}\n{r.stderr}")
        return self.last_json(r.stdout, f"scenario {f.name} ({r.stderr})")

    # adversary c6d64879 A3: a child that makes no progress at all (stuck in one synchronous call, where none of its own 60 s bounds is ever reached) is a test FAILURE. The bound is
    # on PROGRESS, never on the run as a whole (a slow host is slow, not wrong: 7fb8af94 A1, 50bcab4e A3), and it is four of the child's own per-step bounds, so a valid step's own
    # 60 s bound always fires first. Swept with a fake clock in test_the_stall_watch_fails_a_child_with_no_progress_for_its_bound_whatever_the_probe_and_nap_cost.
    STALL_BOUND = 240.0

    @staticmethod
    def direct(fn, clock, deadline: float):
        """The look runner of the fake-clock sweeps: fn() called in line (a look's cost is the fake clock's own advance)."""
        return fn()

    @classmethod
    def stall_watch(cls, progress, clock, sleep, alive, bound: float, t0: float, last, run=None) -> bool:
        """True when the child STALLED: it was seen ALIVE by a liveness check that started at or past `bound` after t0 (taken by the caller BEFORE the child was started, with
        `last` read then: a slow first look counts against the bound; adversary 973451be A2), or after the start of the look that last saw progress() change; False when the
        child was seen ended. Each look runs through run(fn, clock, deadline) (run_by in the real test), so no look starts at or past the deadline and none runs past it (adversary
        c7c28256 A4); a change first seen at or past the deadline is not progress in time. Adversary c7c28256 A5: a late look no longer short-circuits the liveness check, so a child
        that exited before the deadline is never called stalled. A child seen ended is never a stall: Popen.poll() gives no exit time, so an exit just before the deadline and one
        just after it, both first seen ended past it, cannot be told apart by any watcher; an ended child is not hung, and its result is judged by the test's own assertions."""
        run = run or cls.direct
        while True:
            t = clock()
            if not alive():
                return False
            if t - t0 >= bound:   # alive at a check that started at or past the deadline: alive AT the deadline, with no progress since the window opened
                return True
            start = clock()
            if start - t0 >= bound:
                continue
            try:
                cur = run(progress, clock, t0 + bound)
            except TimeoutError:
                continue   # the look was given up at the deadline: the liveness check above decides
            if clock() - t0 >= bound:
                continue   # a change first seen at or past the deadline is not progress in time
            if cur != last:
                last, t0 = cur, start
            left = t0 + bound - clock()
            if left > 0:   # adversary e5e14112 A08: never ask for a nap longer than what is left of the window (a full 0.1 s nap with 0.05 s left asked to sleep past the bound)
                sleep(min(cls.POLL_NAP, left))

    POLL_NAP = 0.1

    def ps_watched(self, script: str, module: Path, sha256: str, progress) -> dict:
        """ps() for a run with no fixed length: the child runs while it makes progress (progress() changes), and STALL_BOUND without progress fails the test and tears it down.
        Each look, the log opens and the launch run by the window's deadline (a look that never returns is a stall too)."""
        f = self.scenario(script, module, sha256)
        out_path, err_path = f.with_suffix(".out.txt"), f.with_suffix(".err.txt")
        t0 = time.monotonic()
        try:
            last = self.run_by(progress, time.monotonic, t0 + self.STALL_BOUND)
            p = self.launch_by(time.monotonic, t0 + self.STALL_BOUND, lambda: (open(out_path, "w", encoding="utf-8"), open(err_path, "w", encoding="utf-8")),
                               lambda out, err: subprocess.Popen([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(f)], stdout=out, stderr=err), self.own)
            stalled = self.stall_watch(progress, time.monotonic, time.sleep, lambda: p.poll() is None, self.STALL_BOUND, t0, last, run=self.run_by)
        except (TimeoutError, OSError) as exc:   # adversary e5e14112 A05/A06: a launch past the deadline or a failed log close; a started child is already owned
            stalled = exc
        if stalled:
            problems = stop_children(self._children)   # every child of this case: the stuck one and the process it races (adversary c7c28256 A8: never raises, every wait bounded)
            self.fail(f"scenario {f.name} made no progress for {self.STALL_BOUND} s (stuck{'' if stalled is True else ': ' + str(stalled)}){' teardown: ' + str(problems) if problems else ''}:\n"
                      f"{self.read_log(out_path)}\n{self.read_log(err_path)}")
        p.wait()
        stdout = self.read_log(out_path)
        if p.returncode != 0:
            raise AssertionError(f"scenario failed ({p.returncode}):\n{stdout}\n{self.read_log(err_path)}")
        return self.last_json(stdout, f"scenario {f.name} ({self.read_log(err_path)})")

    def start_batch(self, name: str, claim_poll: int, specs: str = "", extra: tuple = (), cooldown: str = "0", runner: Path | None = None, deadline_sec: float = 200.0, deadline_utc: datetime | None = None, **env: str) -> subprocess.Popen:
        run_dir, share = self.case / f"run-{name}", self.case / f"share-{name}"
        share.mkdir()
        (share / "cancel").mkdir()
        (share / "notafter").mkdir()
        e = dict(os.environ)
        e.update({"FAKE_EVENTS": str(self.case / f"events-{name}.log"), "FAKE_SHARE": str(share), "FAKE_CLAIM_PATH": str(self.claim_path), "FAKE_LEG_ROOT": str(self.case / f"root-{name}"),
                  "FAKE_CAPS_EVENTS": str(self.case / f"caps-{name}.log")})
        e.update(env)
        args = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(runner or LEASE_RUNNER), "-LegSpec", specs or str(self.spec), "-RunDir", str(run_dir), "-SourceCommit", "a" * 40,
                "-BuildManifestSha256", "b" * 64, "-ClaimDir", str(self.claims), "-QuietScript", str(self.tmp / "fake-quiet.ps1"), "-LegScript", str(self.tmp / "fake-leg.ps1"),
                "-UmRunScript", str(self.tmp / "fake-umrun.ps1"), "-AgentShare", str(share), "-LegBudgetSec", "60", "-LeaseMarginSec", "0", "-ClaimPollSec", str(claim_poll),
                "-RecheckSec", "1", "-LeaseCooldownSec", cooldown, "-DeadlineUtc", utc_iso(deadline_utc or datetime.now(timezone.utc) + timedelta(seconds=deadline_sec)), *extra]
        out_path = self.case / f"stdout-{name}.txt"
        with open(out_path, "w", encoding="utf-8") as out_file:
            p = subprocess.Popen(args, stdout=out_file, stderr=subprocess.STDOUT, text=True, env=e)
        p.out_path = out_path   # type: ignore[attr-defined]
        p.run_dir = run_dir     # type: ignore[attr-defined]
        self._children.append(p)
        return p

    @staticmethod
    def batch_log(p: subprocess.Popen) -> str:
        f = Path(p.run_dir) / "batch.log"   # type: ignore[attr-defined]
        return f.read_text(encoding="utf-8", errors="replace") if f.exists() else ""

    def wait_for(self, predicate, what: str, timeout: float = 90.0) -> None:
        t0 = time.time()
        while time.time() - t0 < timeout:
            if predicate():
                return
            time.sleep(0.2)
        self.fail(f"timed out waiting for {what}")

    def claim_taken_utc(self, p: subprocess.Popen) -> datetime:
        import re
        m = re.search(r"CLAIM_TAKEN batch=1 nonce=\S+ expiresUtc=(\S+)", self.batch_log(p))
        if m is None:   # adversary a5b270cc A7 (sibling): the stdout file is read only on the failure path, and an unreadable one never replaces the failure
            self.fail(f"no CLAIM_TAKEN line:\n{self.batch_log(p)}\n{self.read_log(Path(p.out_path))}")   # type: ignore[attr-defined]
        return datetime.fromisoformat(m.group(1).replace("Z", "+00:00")[:26] + "+00:00" if "+" not in m.group(1)[-6:] else m.group(1))

    def test_a_lease_batch_that_waited_longer_takes_the_claim_before_a_later_one_that_polls_faster(self) -> None:
        sleeper = subprocess.Popen([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", "Start-Sleep -Seconds 180"])
        self._children.append(sleeper)
        time.sleep(1.0)
        foreign = self.ps(f"$r = Request-VenueClaim -Venue bachelor -RunDir 'run-foreign' -Purpose foreign -TtlSec 3600 -ClaimDir $d -OwnerPid {sleeper.pid}\n"
                          "[pscustomobject]@{ granted = [bool]$r.granted; nonce = $r.claim.nonce } | ConvertTo-Json -Compress")
        self.assertTrue(foreign["granted"])
        pa = self.start_batch("A", claim_poll=5)      # arrives first, polls its turn every 5 s
        self.wait_for(lambda: "CLAIM_HELD" in self.batch_log(pa), "A waiting behind the foreign claim")
        pb = self.start_batch("B", claim_poll=1)      # arrives later, polls every second
        self.wait_for(lambda: "CLAIM_HELD" in self.batch_log(pb), "B waiting behind the foreign claim")
        rel = self.ps(f"[pscustomobject]@{{ rel = (Release-VenueClaim -Venue bachelor -Nonce '{foreign['nonce']}' -ClaimDir $d) }} | ConvertTo-Json -Compress")
        self.assertEqual(rel["rel"], "RELEASED")
        for p in (pa, pb):
            p.wait(timeout=180)
        outs = [Path(p.out_path).read_text(encoding="utf-8", errors="replace") for p in (pa, pb)]   # type: ignore[attr-defined]
        self.assertEqual([p.returncode for p in (pa, pb)], [0, 0], "\n----\n".join(outs))
        self.assertLess(self.claim_taken_utc(pa), self.claim_taken_utc(pb), "B, the later arrival, polled faster and took the claim first: the lease batch is not first-come-first-served")
        self.assertFalse(self.claim_path.exists(), "a claim was left behind")
        self.assertEqual(list(self.ticket_dir.glob("*.ticket.json")) if self.ticket_dir.exists() else [], [], "a ticket was left behind")
        self.assertIn("TICKET_TAKEN", self.batch_log(pa))

    READY_FIRST = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Phase cooldown -StaleAfterSec 600
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$b1 = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B
$rel = Release-VenueClaim -Venue bachelor -Nonce $b1.claim.nonce -ClaimDir $d
$endB = Remove-VenueTicket $B
Start-Sleep -Milliseconds 30
$C = New-VenueTicket -Venue bachelor -RunDir 'run-C' -ClaimDir $d
$phaseBefore = (Get-VenueTickets -Venue bachelor -ClaimDir $d | Where-Object { $_.ticket.runDir -eq 'run-A' }).ticket.phase
$a1 = Request-VenueClaim -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Ticket $A
$phaseAfter = (Get-VenueTickets -Venue bachelor -ClaimDir $d | Where-Object { $_.ticket.runDir -eq 'run-A' }).ticket.phase
$c1 = Request-VenueClaim -Venue bachelor -RunDir 'run-C' -ClaimDir $d -Ticket $C
$relA = Release-VenueClaim -Venue bachelor -Nonce $a1.claim.nonce -ClaimDir $d
[pscustomobject]@{ b1 = $b1.state; b1Granted = [bool]$b1.granted; b1Pos = $b1.position; rel = $rel; endB = $endB; c1 = $c1.state; c1Granted = [bool]$c1.granted; phaseBefore = $phaseBefore
  a1 = $a1.state; a1Granted = [bool]$a1.granted; phaseAfter = $phaseAfter; relA = $relA } | ConvertTo-Json -Compress
"""

    def test_a_not_ready_ticket_never_blocks_a_ready_waiter_and_keeps_its_place(self) -> None:
        r = self.ps(self.READY_FIRST)
        self.assertEqual((r["b1"], r["b1Granted"], r["b1Pos"]), ("TAKEN", True, 2), "A is in a not-ready wait (cooldown): the ready B behind it takes the free claim")
        self.assertEqual((r["rel"], r["endB"]), ("RELEASED", "REMOVED"))
        self.assertEqual(r["phaseBefore"], "cooldown")
        self.assertEqual((r["a1"], r["a1Granted"]), ("TAKEN", True), "A kept its place through B's turn: once A is ready it is ahead of C, which arrived after it, and takes the claim")
        self.assertEqual(r["phaseAfter"], "waiting", "a request refreshes the caller's ticket to ready")
        self.assertEqual((r["c1"], r["c1Granted"]), ("QUEUED", False), "C arrived after A and A is now ready ahead of it: C waits behind A")
        self.assertEqual(r["relA"], "RELEASED")

    CASE_SPELLING = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Phase COOLDOWN -StaleAfterSec 600
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$phaseA = (Get-VenueTickets -Venue bachelor -ClaimDir $d | Where-Object { $_.ticket.runDir -eq 'run-A' }).ticket.phase
$b1 = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B
[pscustomobject]@{ phaseA = $phaseA; b1 = $b1.state; b1Granted = [bool]$b1.granted } | ConvertTo-Json -Compress
"""

    def test_a_cooldown_phase_in_any_letter_case_is_stored_as_cooldown_and_never_blocks_a_ready_waiter(self) -> None:
        # adversary A2 (r3 pass 1): ValidateSet accepts COOLDOWN and kept it, the case-sensitive readiness test then took the not-ready ticket for the ready head, and B was QUEUED behind it
        r = self.ps(self.CASE_SPELLING)
        self.assertEqual(r["phaseA"], "cooldown", "the phase is stored in its one spelling")
        self.assertEqual((r["b1"], r["b1Granted"]), ("TAKEN", True), "a cooldown ticket, however spelled, never blocks a ready waiter behind it")

    def wait_for_cooldown_ticket(self, p: subprocess.Popen) -> None:
        # BATCH_WAIT is logged BEFORE the ticket is taken (the ticket call is a bounded read on its own thread), so wait for the TICKET_TAKEN line: the ticket file exists once it is logged
        try:
            self.wait_for(lambda: "TICKET_TAKEN batch=2" in self.batch_log(p), "batch 2's cooldown ticket taken")
        except AssertionError as exc:
            self.fail(f"{exc}\n{self.batch_log(p)}")

    def test_a_slow_ticket_worker_leaves_no_ticket_at_batch_wait_and_the_helper_waits_for_ticket_taken(self) -> None:
        # Grok CoS G2(b) (#878): the r4 race was a heartbeat test that waited for BATCH_WAIT, logged before the cooldown ticket is taken. The ticket worker is made SLOW here (a copy of
        # the module whose New-VenueTicket sleeps 2.5 s, inside Invoke-BatchTicketCall's 5 s bound): at BATCH_WAIT there is no ticket yet, and wait_for_cooldown_ticket (the wait the heartbeat
        # test uses) returns only once the ticket file exists. A helper that waited for BATCH_WAIT would find none here.
        text = MODULE.read_text(encoding="utf-8")
        anchor = "    New-Item -ItemType Directory -Force -Path $dir | Out-Null\n    $ownerStart = Get-VenueProcessStartUtc $OwnerPid"
        self.assertEqual(text.count(anchor), 1, "slow-worker anchor moved")
        runner = copy_with_siblings(LEASE_RUNNER, Path(tempfile.mkdtemp(prefix="slow-", dir=self.case)))
        (runner.parent / MODULE.name).write_text(text.replace(anchor, "    Start-Sleep -Milliseconds 2500\n" + anchor), encoding="utf-8")
        import shutil   # the runner reads the agent's own script at ..\bachelor\ultra-magnus-agent.ps1 for the liveness read-back
        (runner.parent.parent / "bachelor").mkdir(exist_ok=True)
        shutil.copy2(DV.parent / "bachelor" / "ultra-magnus-agent.ps1", runner.parent.parent / "bachelor" / "ultra-magnus-agent.ps1")
        spec_b = self.tmp / "fx-b.json"
        spec_b.write_text(json.dumps({"schema": "mlv-app/dual-venue-leg/v1", "card": "TEST-CARD", "legId": "fx-b", "backends": ["cpu", "cuda"], "scaleFactor": 1}), encoding="utf-8")
        p = self.start_batch("S", claim_poll=1, specs=f"{self.spec},{spec_b}", extra=("-TicketBeatSec", "1"), cooldown="14", runner=runner, FAKE_LEASE_REMAIN="70,2700", FAKE_LEG_REMAIN="50,2600")
        def tickets() -> list:
            return list(self.ticket_dir.glob("*.ticket.json")) if self.ticket_dir.exists() else []
        try:
            self.wait_for(lambda: "BATCH_WAIT batch=2" in self.batch_log(p), "batch 2's BATCH_WAIT line")
        except AssertionError as exc:
            self.fail(f"{exc}\n{self.batch_log(p)}")
        self.assertEqual(tickets(), [], f"a ticket exists at BATCH_WAIT although the worker is slow: the slow-worker seam did not bite\n{self.batch_log(p)}")
        self.wait_for_cooldown_ticket(p)
        self.assertEqual(len(tickets()), 1, f"TICKET_TAKEN is logged but the ticket file is not there\n{self.batch_log(p)}")
        log = self.batch_log(p)
        self.assertLess(log.index("BATCH_WAIT batch=2"), log.index("TICKET_TAKEN batch=2"))
        p.wait(timeout=180)

    ATOMIC_PHASE = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d
$r1 = Update-VenueTicket -Ticket $A -Phase 'CoolDown' -StaleAfterSec 600
$p1 = (Get-Content -LiteralPath $A.path -Raw | ConvertFrom-Json).phase
$r2 = Update-VenueTicket -Ticket $A -Phase 'PROBING'
$p2 = (Get-Content -LiteralPath $A.path -Raw | ConvertFrom-Json).phase
$r3 = Update-VenueTicket -Ticket $A
$p3 = (Get-Content -LiteralPath $A.path -Raw | ConvertFrom-Json).phase
$bad = 'none'; try { [void](Update-VenueTicket -Ticket $A -Phase 'bogus') } catch { $bad = 'refused' }
$p4 = (Get-Content -LiteralPath $A.path -Raw | ConvertFrom-Json).phase
$left = @(Get-ChildItem -LiteralPath (Split-Path -Parent $A.path) -Force | Where-Object { $_.Name -notlike '*.ticket.json' -and $_.Name -ne '.ticket.lock' }).Count   # .ticket.lock is the ticket folder's lock file, left in place by design (never listed)
[pscustomobject]@{ r1 = $r1; p1 = $p1; r2 = $r2; p2 = $p2; r3 = $r3; p3 = $p3; bad = $bad; p4 = $p4; left = $left } | ConvertTo-Json -Compress
"""

    def test_update_venue_ticket_stores_one_lower_case_spelling_of_a_known_phase_and_refuses_an_unknown_one(self) -> None:
        # Grok CoS G5 (#878): New-VenueTicket validates and lower-cases the phase; Update-VenueTicket stored any string as given. The set is every phase a caller passes (the chain
        # sets probing and supplementary, Invoke-VenueChain.ps1; the lease batch cooldown), wider than the CoS's suggested three.
        r = self.ps(self.ATOMIC_PHASE)
        self.assertEqual((r["r1"], r["p1"]), ("OK", "cooldown"), "a mixed-case phase is stored lower-case")
        self.assertEqual((r["r2"], r["p2"]), ("OK", "probing"))
        self.assertEqual((r["r3"], r["p3"]), ("OK", "probing"), "no -Phase keeps the stored phase")
        self.assertEqual((r["bad"], r["p4"]), ("refused", "probing"), "an unknown phase is refused and the ticket is unchanged")
        self.assertEqual(r["left"], 0, "a temp file was left beside the tickets")

    def test_a_cooldown_ticket_is_kept_alive_by_a_heartbeat_not_a_lifetime_as_long_as_the_wait(self) -> None:
        # adversary A3 (r3 pass 1): the ticket lived waitSec + 120 s, clamped to 86400 s, so a 172800 s cooldown (2880 min) let a ready waiter reap the live holder's ticket mid-wait
        # and the holder came back behind it. Now the lifetime is short and the wait refreshes the heartbeat (-TicketBeatSec).
        spec_b = self.tmp / "fx-b.json"
        spec_b.write_text(json.dumps({"schema": "mlv-app/dual-venue-leg/v1", "card": "TEST-CARD", "legId": "fx-b", "backends": ["cpu", "cuda"], "scaleFactor": 1}), encoding="utf-8")
        p = self.start_batch("W", claim_poll=1, specs=f"{self.spec},{spec_b}", extra=("-TicketBeatSec", "1"), cooldown="14", FAKE_LEASE_REMAIN="70,2700", FAKE_LEG_REMAIN="50,2600")
        self.wait_for_cooldown_ticket(p)
        def ticket() -> dict:
            files = list(self.ticket_dir.glob("*.ticket.json")) if self.ticket_dir.exists() else []
            self.assertEqual(len(files), 1, f"one cooldown ticket expected, found {files}\n{self.batch_log(p)}")
            return json.loads(files[0].read_text(encoding="utf-8"))
        t1 = ticket()
        self.assertEqual(t1["phase"], "cooldown")
        self.assertLessEqual(t1["staleAfterSec"], 900, "the ticket's lifetime must not grow with the wait")
        time.sleep(4.0)
        t2 = ticket()
        self.assertNotEqual(t1["heartbeatUtc"], t2["heartbeatUtc"], "the wait refreshed no heartbeat: a long cooldown outlives its ticket")
        p.wait(timeout=180)

    def test_the_ticket_is_never_removed_by_unbounded_io_on_a_deadline_bound_path(self) -> None:
        # adversary A1 (r3 pass 1): Close-BatchTicket ran Remove-VenueTicket inline in the input-guard refusal and the DEADLINE break, ahead of the bounded release and the typed refusal;
        # a claim folder that stalls held them past -DeadlineUtc. Those paths leave the ticket to be reaped as dead-pid (the process ends right after); the grant path removes it bounded.
        import re
        run = LEASE_RUNNER.read_text(encoding="utf-8")
        func = re.search(r"function Close-BatchTicket.*?\n}\n", run, re.S)
        self.assertIsNotNone(func)
        self.assertIn("Invoke-BatchTicketCall", func.group(0), "the ticket removal is not bounded")
        helper = re.search(r"function Invoke-BatchTicketCall.*?\n}\n", run, re.S)
        self.assertIsNotNone(helper)
        self.assertIn("Invoke-VenueBoundedRead", helper.group(0), "the ticket helper is not a bounded read")
        self.assertNotRegex(func.group(0), r"Remove-VenueTicket \$t\)\s*\}\s*catch", "the ticket is removed inline")
        hit_block = run[run.index("        if ($hit) {"):run.index("        if ($hit) {") + 700]
        self.assertNotIn("Close-BatchTicket", hit_block, "the input-guard refusal removes the ticket inline")
        dl_block = run[run.index("    if ($null -eq $claim) {"):run.index("    if ($null -eq $claim) {") + 400]
        self.assertNotIn("Close-BatchTicket", dl_block, "the DEADLINE break removes the ticket inline")

    BUSY_HOLDER = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Phase cooldown -StaleAfterSec 600
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$fs = [IO.File]::Open($A.path, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
try { $b1 = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B } finally { $fs.Dispose() }
[pscustomobject]@{ b1 = $b1.state; b1Granted = [bool]$b1.granted } | ConvertTo-Json -Compress
"""

    def test_a_ticket_being_rewritten_whose_phase_cannot_be_read_never_blocks_a_ready_waiter(self) -> None:
        # adversary pass 2 A2: a cooldown ticket held by a writer reads as BUSY with no parsed ticket; its missing phase passed the readiness filter and QUEUED the ready B on a free claim
        r = self.ps(self.BUSY_HOLDER)
        self.assertEqual((r["b1"], r["b1Granted"]), ("TAKEN", True), "an unreadable ticket's phase is unknown: it is not ready, so it cannot block")

    # The race test's 60 s HANG bound, in its two shapes: the PowerShell wait (every hold and the publish wait) and the python updater-ready wait. Each reads the clock BEFORE every
    # look, so no look STARTS at or past the bound, the first one included (adversary c6d64879 A1: the wait entered at 62 s, after a 62 s marker write, looked once before its
    # first deadline check; a5b270cc A1: a 3 s oversleep from 59.2 s started a look at 62.2 s); and it reads the clock again AFTER the look, so a signal first SEEN at or past the
    # bound fails however long one look takes (adversary d4e4e272 A1 and its sibling).
    # Adversary e5e14112 A08: the look was a synchronous Test-Path, so a look that never returned held the hold past its 60 s (bounded only by the parent's 240 s stall watch).
    # Each look is now [FifoRaceLook]::Exists(path, ms left): File.Exists on a pool thread, given only what is left of the 60 s; -1 = not answered by then (late). The nap asked
    # for is never longer than what is left either.
    HANG_WAIT = ("while ($true) {{ if ($sw.Elapsed.TotalSeconds -ge 60) {{ {late} }}; $seen = [FifoRaceLook]::Exists({path}, 60000.0 - $sw.Elapsed.TotalMilliseconds); "
                 "if ($seen -lt 0 -or $sw.Elapsed.TotalSeconds -ge 60) {{ {late} }}; if ($seen -gt 0) {{ break }}; "
                 "Start-Sleep -Milliseconds ([int][Math]::Floor([Math]::Max(0.0, [Math]::Min(5.0, 60000.0 - $sw.Elapsed.TotalMilliseconds)))) }}")
    RACE_LOOK_TYPE = (
        "if (-not ('FifoRaceLook' -as [type])) { Add-Type -TypeDefinition @'\n"
        "public static class FifoRaceLook {\n"
        "    public static int Exists(string path, double msLeft) {\n"
        "        if (!(msLeft > 0)) { return -1; }\n"
        "        var sw = System.Diagnostics.Stopwatch.StartNew();   // adversary 97fbcc38 A3: a delegate the pool starts late never starts its look past the deadline\n"
        "        var t = System.Threading.Tasks.Task.Run(() => sw.Elapsed.TotalMilliseconds < msLeft && System.IO.File.Exists(path));\n"
        "        return t.Wait(System.TimeSpan.FromMilliseconds(System.Math.Min(msLeft, 3600000.0))) ? (t.Result ? 1 : 0) : -1;\n"
        "    }\n"
        "}\n"
        "'@ }\n")
    HANG_BOUND = 60.0
    SWEEP_PROBE = (0.01, 0.68, 5.0)   # what one look costs (a loaded host or a slow share can stall one Test-Path / exists() for seconds)
    SWEEP_NAP = (0.1, 0.75, 3.0)      # what one poll sleep really takes (5 ms / 100 ms asked; a loaded host oversleeps)
    SWEEP_APPEAR = tuple(i * 2.5 for i in range(49)) + (59.0, 59.9, 59.99, 60.0, 60.01, 60.1)   # when the signal lands: 0..120 s in 2.5 s steps, plus the edge of the bound
    # adversary a5b270cc A2: the grid's looks never end inside (60, 60.01), so a cutoff moved to 60.01 passed it. These rows put ONE look at an exact time (probe = that time, the
    # first look ends there): (look ends at, signal lands at, passes). A look ending at 60.005 s that sees a signal from 60.002 s must fail at any cutoff above 60 s.
    SWEEP_EDGE = ((59.999, 59.999, True), (59.9999, 59.0, True), (60.0, 60.0, False), (60.0, 59.5, False), (60.005, 60.002, False), (60.0001, 60.0001, False))
    # adversary c6d64879 A1: the time the wait is ENTERED (what the marker write before it, or the process start before the python wait, already cost). The signal is already there
    # at entry (the worst case: any look would see it). Entered at or past the bound: no look at all, and it fails; entered before: one look, which passes iff it ends before the bound.
    SWEEP_ENTER = (0.0, 30.0, 59.0, 59.9, 59.99, 59.999, 60.0, 60.0001, 60.01, 60.1, 61.0, 62.0, 120.0)

    LOG_READ_BOUND = 30.0

    @classmethod
    def read_log(cls, path: Path, limit: float | None = None) -> str:
        """A diagnostic file's text for a failure message; an unreadable file (gone, or held without read sharing) is named, never raised over the failure it explains, and a read
        that does not return within `limit` s (a share that stopped answering) is named too, never waited on (adversary c7c28256 A7)."""
        limit = cls.LOG_READ_BOUND if limit is None else limit
        try:
            return cls.run_by(lambda: path.read_text(encoding="utf-8", errors="replace"), time.monotonic, time.monotonic() + limit)
        except TimeoutError:
            return f"<{path.name} unreadable: the read did not return within {limit} s>"
        except OSError as exc:
            return f"<{path.name} unreadable: {exc}>"

    @classmethod
    def hang_wait(cls, seen, clock, sleep, alive=lambda: True, bound: float = 60.0, t0: float | None = None, run=None) -> tuple[bool, bool]:
        """(seen, late): read the clock, THEN look for the signal, THEN read the clock again; stop on a sighting, at the bound, or when the process it waits on is gone. No look
        starts at or past the bound, the first one included (adversary c6d64879 A1), and a signal first seen at or past it is late. t0: when the clock started (read BEFORE the
        signal's writer was started; adversary a5b270cc A5). Each look runs through run(fn, clock, t0 + bound) (run_by in the real test: a look is given only what is left of
        the bound and is given up at it, adversary c7c28256 A4); a look given up is late."""
        run = run or cls.direct
        t0 = clock() if t0 is None else t0
        while True:
            if clock() - t0 >= bound:
                return False, True
            try:
                hit = run(seen, clock, t0 + bound)
            except TimeoutError:
                return False, True
            late = clock() - t0 >= bound
            if late or hit or not alive():
                return hit, late
            left = t0 + bound - clock()
            if left > 0:   # adversary e5e14112 A08: the nap asked for is never longer than what is left of the bound
                sleep(min(cls.POLL_NAP, left))

    def hang_sweep_points(self) -> list:
        """(enter, probe, nap, appear) for every point the sweep runs, in order: the grid (entered at 0), the SWEEP_EDGE rows (entered at 0; the nap there is 3 s, so a second look
        would start past the bound and is itself a failure), then the SWEEP_ENTER rows (signal already there at entry)."""
        grid = [(0.0, p, n, a) for p in self.SWEEP_PROBE for n in self.SWEEP_NAP for a in self.SWEEP_APPEAR]
        edge = [(0.0, look_at, 3.0, appear) for look_at, appear, _ in self.SWEEP_EDGE]
        enter = [(e, p, n, e) for p in self.SWEEP_PROBE for n in self.SWEEP_NAP for e in self.SWEEP_ENTER]
        return grid + edge + enter

    def check_hang_sweep(self, shape: str, results: list) -> None:
        # results: (enter, probe, nap, appear, passed, looks, late_start), one per hang_sweep_points() point and in that order (adversary c6d64879 A6: the points are matched one
        # for one, so a repeated point never stands in for the grid). Grid: a signal landing at or past the bound fails; one landing a look and a nap before it passes; no look
        # starts at or past the bound; at most bound / (probe + nap) + 2 looks. SWEEP_EDGE and SWEEP_ENTER rows: each its exact expected outcome and look count.
        points = self.hang_sweep_points()
        self.assertEqual([tuple(r[:4]) for r in results], points, f"{shape}: the sweep did not run exactly its points")
        grid, n_edge = len(self.SWEEP_PROBE) * len(self.SWEEP_NAP) * len(self.SWEEP_APPEAR), len(self.SWEEP_EDGE)
        bad = []
        for enter, probe, nap, appear, passed, looks, late_start in results[:grid]:
            if appear >= self.HANG_BOUND and passed:
                bad.append(("landed at/after the bound and passed", probe, nap, appear))
            if appear + probe + nap < self.HANG_BOUND - 1e-6 and not passed:
                bad.append(("landed in time and failed", probe, nap, appear))
            if late_start:
                bad.append(("a look started at/after the bound", probe, nap, appear))
            if looks > self.HANG_BOUND / (probe + nap) + 2:
                bad.append(("did not end at the bound", probe, nap, appear, looks))
        for (look_at, appear, want), (enter, probe, nap, got_appear, passed, looks, late_start) in zip(self.SWEEP_EDGE, results[grid:grid + n_edge]):
            if passed != want or looks != 1 or late_start:
                bad.append(("edge row", look_at, appear, "want", want, "got", passed, looks, late_start))
        for enter, probe, nap, appear, passed, looks, late_start in results[grid + n_edge:]:
            want = (False, 0) if enter >= self.HANG_BOUND else (enter + probe < self.HANG_BOUND, 1)
            if (passed, looks) != want or late_start:
                bad.append(("entry row", enter, probe, nap, "want (passed, looks)", want, "got", passed, looks, late_start))
        self.assertEqual(bad, [], f"{shape}: the 60 s hang bound is wrong at {len(bad)} of {len(results)} points")

    def test_every_race_hang_bound_fails_a_signal_first_seen_at_or_past_60_s_whatever_the_probe_and_nap_cost(self) -> None:
        # TIMING-BOUND-SWEEP (r4, r5): both shapes, driven by a fake clock (no real sleep), over every hang_sweep_points() point: entry time x look cost x poll-sleep cost x landing time.
        points = self.hang_sweep_points()
        results, over_asks = [], []
        for enter, probe, nap, appear in points:
            now, looks, late_start = [enter], [0], [False]
            def seen(probe=probe, appear=appear, now=now, looks=looks, late_start=late_start) -> bool:
                late_start[0] = late_start[0] or now[0] >= self.HANG_BOUND
                now[0] += probe
                looks[0] += 1
                return now[0] >= appear
            def oversleep(sec: float, nap=nap, now=now, point=(enter, probe, nap, appear)) -> None:
                if sec > self.HANG_BOUND - now[0] + 1e-9:   # adversary e5e14112 A08: a nap ASKED past the bound (the host may still oversleep it; that is modelled by `nap`)
                    over_asks.append((point, now[0], sec))
                now[0] += nap
            hit, late = self.hang_wait(seen, lambda now=now: now[0], oversleep, t0=0.0, run=self.fake_run(now))   # the real wait's run_by, on the fake clock
            results.append((enter, probe, nap, appear, hit and not late, looks[0], late_start[0]))
        self.check_hang_sweep("python updater-ready wait", results)
        self.assertEqual(over_asks, [], "the python wait asked for a nap past its bound")
        # adversary a5b270cc A5 / c6d64879 A1: the updater is started at t=0 and writes ready at 61 s, and the parent resumes only at 62 s: late, and with no look at all
        probes = []
        self.assertEqual(self.hang_wait(lambda: probes.append(1) or True, lambda: 62.0, lambda _s: None, t0=0.0), (False, True), "a wait entered past the bound did not fail")
        self.assertEqual(probes, [], "a wait entered past the bound still looked for its signal")
        # the PowerShell wait exactly as the holds use it, with Test-Path, Start-Sleep and the stopwatch faked in one process
        loop = self.HANG_WAIT.format(path="'sig'", late="return 'LATE'")
        rows = ", ".join(f"@({e!r}, {p!r}, {n!r}, {a!r})" for e, p, n, a in points)   # an array of arrays (the comma operator, never flattened)
        # (adversary e5e14112 A08: the look is the bounded [FifoRaceLook]::Exists, faked here as a class: a look whose cost would carry it past what is left is given up AT the
        # bound and answers -1, as the real one does when its pool-thread File.Exists has not answered; every nap asked for is checked against what is left)
        r = self.ps(f"""
class FifoRaceLook {{
    static [int] Exists([string]$Path, [double]$MsLeft) {{
        if ($global:Now -ge 60) {{ $global:LateStart = $true }}
        if (-not ($MsLeft -gt 0)) {{ return -1 }}
        $global:Looks++
        $end = $global:Now + $MsLeft / 1000.0
        if ($global:Now + $global:Probe -gt $end) {{ $global:Now = $end; return -1 }}
        $global:Now += $global:Probe
        if ($global:Now -ge $global:Appear) {{ return 1 }}
        return 0
    }}
}}
function Start-Sleep {{ param([int]$Milliseconds) if ($Milliseconds -gt (60000.0 - $global:Now * 1000.0) + 1e-6) {{ $global:OverAsk++ }}; $global:Now += $global:Nap }}
function Invoke-HangWait {{
    $sw = [pscustomobject]@{{ }}; Add-Member -InputObject $sw -MemberType ScriptProperty -Name Elapsed -Value {{ [pscustomobject]@{{ TotalSeconds = $global:Now; TotalMilliseconds = $global:Now * 1000.0 }} }}
    {loop}
    'SEEN'
}}
$out = [System.Collections.Generic.List[object]]::new()
foreach ($pt in @({rows})) {{
    $global:Now = [double]$pt[0]; $global:Looks = 0; $global:LateStart = $false; $global:OverAsk = 0; $global:Probe = [double]$pt[1]; $global:Nap = [double]$pt[2]; $global:Appear = [double]$pt[3]
    $res = @(Invoke-HangWait)
    $out.Add([pscustomobject]@{{ enter = $pt[0]; probe = $pt[1]; nap = $pt[2]; appear = $pt[3]; passed = ($res.Count -eq 1 -and $res[0] -ceq 'SEEN'); looks = $global:Looks; lateStart = $global:LateStart; overAsk = $global:OverAsk }})
}}
[pscustomobject]@{{ rows = @($out) }} | ConvertTo-Json -Compress -Depth 4
""")
        self.check_hang_sweep("PowerShell hold wait", [(x["enter"], x["probe"], x["nap"], x["appear"], x["passed"], x["looks"], x["lateStart"]) for x in r["rows"]])
        self.assertEqual([x for x in r["rows"] if x["overAsk"] != 0], [], "the PowerShell hold wait asked for a nap past its bound")

    # adversary c6d64879 A2: the writer's code, comments dropped, EXACTLY (case and spelling included): its only write is to its own private CreateNew temp, flushed to disk
    # (Flush($true)), then ONE replace-existing rename over the live path (MoveFileEx: a reader sees the whole old ticket or the whole new one; not [IO.File]::Replace, ReplaceFileW is
    # not atomic for a concurrent open). A list of refused spellings was beaten twice (a5b270cc A3, c6d64879 A2), so nothing but these lines passes; a change to the shipped
    # writer is a change this race test must be re-reviewed for.
    WRITER_CODE = (
        "param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][byte[]]$Bytes, [Diagnostics.Stopwatch]$Clock = $null, [ValidateRange(0.0, 3600.0)][double]$BudgetSec = 0)",
        "$tmp = $Path + '.' + [guid]::NewGuid().ToString('N') + '.tmp'",
        "try {",
        "if ($BudgetSec -gt 0 -and $null -ne $Clock -and $Clock.Elapsed.TotalSeconds -ge $BudgetSec) { throw 'TICKET_BUDGET the budget ended before the temp write: nothing was written' }",
        "$fs = [IO.File]::Open($tmp, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)",
        "try { $fs.Write($Bytes, 0, $Bytes.Length); $fs.Flush($true) } finally { $fs.Dispose() }",
        "if ($BudgetSec -gt 0 -and $null -ne $Clock -and $Clock.Elapsed.TotalSeconds -ge $BudgetSec) { throw 'TICKET_BUDGET the budget ended before the rename: nothing was published' }",
        "[IO.File]::Move($tmp, $Path, $true)",
        "} finally { if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue } }",
    )
    # The heartbeat's one read of the ticket, whitespace dropped and lower-cased: the only open, the only FileMode and the only FileAccess in Update-VenueTicket.
    UPDATER_READ_OPEN = "[io.file]::open($ticket.path,[io.filemode]::open,[io.fileaccess]::read,([io.fileshare]::read-bor[io.fileshare]::delete))"
    # adversary c7c28256 A2: everything Update-VenueTicket may RUN (from its AST, lower-cased): the commands and the method calls this race test was reviewed for. A list of refused
    # spellings was beaten by the alias `ac` (Add-Content); a name outside these sets, a '&' / '.' call, a computed command or member name, or a redirection fails the pin.
    UPDATER_COMMANDS = frozenset({"convertto-venueticketphase", "resolve-venuenow", "start-sleep", "get-venuebackoffms", "test-path", "enter-venueticketlock", "convertfrom-json",
                                  "test-venueadoptedbyname", "convertto-venueutc", "write-venueticketatomic", "convertto-venueticketbytes", "exit-venueticketlock"})
    UPDATER_CALLS = frozenset({"[diagnostics.stopwatch]::startnew", "[math]::max", "[math]::min", "[io.file]::open", "[io.streamreader]::new", "[text.utf8encoding]::new",
                               ".readtoend", ".dispose", ".tostring"})

    def pin_ticket_writers(self, src: str) -> None:
        """The publish of an older ticket's rewrite is pinned STRUCTURALLY (the held race rounds cannot stop inside the rename itself): Write-VenueTicketAtomic is exactly
        WRITER_CODE, and Update-VenueTicket writes the ticket ONLY through it. The heartbeat is checked whitespace-free and lower-cased (PowerShell names are case-insensitive), so
        no spelling or case of a write gets past: no 'write' at all but the one writer call (a write-capable open, an enum given as 'Write', .Write, WriteAllBytes, StreamWriter),
        no open but its one read, and no truncation, rename, copy, item or content cmdlet, or indirection."""
        import hashlib
        import re
        # adversary 973451be A1: comments are dropped by PowerShell's OWN tokenizer (Parser.ParseInput), never by a regex: a '# <#' line comment opened a regex block comment
        # that erased a live write. Each function must be defined exactly once in the whole module (a later definition would replace it), and the module must parse cleanly.
        # Adversary c7c28256 A3: the child reads the scratch file ONCE as bytes and reports their SHA-256; the pin holds only if those are src's own bytes (a second writer that
        # replaced the file between this write and the child's read made the pin certify other bytes than the copy the race embeds).
        data = src.encode("utf-8")
        f = self.case / f"pin-{len(list(self.case.glob('pin-*.psm1')))}.psm1"
        f.write_bytes(data)
        out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", f"""
$bytes = [IO.File]::ReadAllBytes({self.psq(f)}); $text = [Text.UTF8Encoding]::new($false).GetString($bytes); $tokens = $null; $errs = $null
$ast = [System.Management.Automation.Language.Parser]::ParseInput($text, [ref]$tokens, [ref]$errs)
$res = [ordered]@{{ sha256 = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes)); errors = @($errs).Count }}
foreach ($name in 'Write-VenueTicketAtomic', 'Update-VenueTicket') {{
    $fns = @($ast.FindAll({{ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -ieq $name }}, $true))
    if ($fns.Count -ne 1) {{ $res[$name] = $fns.Count; continue }}
    $s = $fns[0].Extent.StartOffset; $e = $fns[0].Extent.EndOffset; $sb = [Text.StringBuilder]::new(); $pos = $s
    foreach ($t in $tokens) {{ if ($t.Kind -eq 'Comment' -and $t.Extent.StartOffset -ge $s -and $t.Extent.EndOffset -le $e) {{ [void]$sb.Append($text, $pos, $t.Extent.StartOffset - $pos); $pos = $t.Extent.EndOffset }} }}
    [void]$sb.Append($text, $pos, $e - $pos)
    $res[$name] = @($sb.ToString() -split "\\r?\\n" | ForEach-Object {{ $_.Trim() }} | Where-Object {{ $_ }})
    # adversary c7c28256 A2: what the function RUNS, from the AST: every command (its literal name, or '?dynamic' / '?<operator>' for an invoked expression or a '&' / '.' call),
    # every method call ('[type]::name' for a static one, '.name' on an instance, '?dynamic' for a computed name) and every redirection
    $cmds = @($fns[0].FindAll({{ param($a) $a -is [System.Management.Automation.Language.CommandAst] }}, $true) | ForEach-Object {{
        $n = $_.GetCommandName(); if ($_.InvocationOperator -ne 'Unknown') {{ '?' + $_.InvocationOperator }} elseif ($null -eq $n) {{ '?dynamic' }} else {{ $n.ToLowerInvariant() }} }})
    $calls = @($fns[0].FindAll({{ param($a) $a -is [System.Management.Automation.Language.InvokeMemberExpressionAst] }}, $true) | ForEach-Object {{
        $m = $_.Member; if ($m -isnot [System.Management.Automation.Language.StringConstantExpressionAst]) {{ '?dynamic' }}
        elseif ($_.Static) {{ ($_.Expression.Extent.Text -replace '\\s', '').ToLowerInvariant() + '::' + $m.Value.ToLowerInvariant() }} else {{ '.' + $m.Value.ToLowerInvariant() }} }})
    $redirs = @($fns[0].FindAll({{ param($a) $a -is [System.Management.Automation.Language.RedirectionAst] }}, $true)).Count
    $res[$name + '#ast'] = [ordered]@{{ commands = @($cmds | Sort-Object -Unique); calls = @($calls | Sort-Object -Unique); redirections = $redirs }}
}}
$res | ConvertTo-Json -Compress -Depth 5
"""], capture_output=True, text=True, timeout=120)
        self.assertEqual(out.returncode, 0, f"the module could not be tokenized:\n{out.stdout}\n{out.stderr}")
        parsed = self.last_json(out.stdout, f"the pin's tokenizer ({out.stderr})")
        self.assertEqual(parsed["sha256"], hashlib.sha256(data).hexdigest().upper(), "the pin parsed other bytes than the source it was given (the scratch file was replaced)")
        self.assertEqual(parsed["errors"], 0, "the module does not parse")
        def body(name: str) -> list[str]:   # the function's code lines, comments dropped, without its 'function X {' and closing '}' lines
            lines = parsed[name]
            self.assertIsInstance(lines, list, f"{name} is defined {lines} times in the module, not once")
            # adversary c7c28256 A1: the two dropped lines must be EXACTLY 'function X {' and '}': code on either one (an append on the closing-brace line) was dropped unchecked
            self.assertEqual((lines[0].lower(), lines[-1]), (f"function {name.lower()} {{", "}"), f"{name} has code on its opening or closing line")
            return lines[1:-1]
        writer = [ln.strip() for ln in body("Write-VenueTicketAtomic")]
        self.assertEqual(tuple(writer), self.WRITER_CODE, "the ticket writer is not the one rename-over of its flushed private temp that this race test was reviewed for")
        ast = parsed["Update-VenueTicket#ast"]   # adversary c7c28256 A2: an ALLOWLIST of what the heartbeat runs, so an alias (ac), a '&' call or a redirection is refused by name
        self.assertEqual(sorted(set(ast["commands"]) - self.UPDATER_COMMANDS), [], "the heartbeat runs a command this race test was not reviewed for")
        self.assertEqual(sorted(set(ast["calls"]) - self.UPDATER_CALLS), [], "the heartbeat calls a method this race test was not reviewed for")
        self.assertEqual(ast["redirections"], 0, "the heartbeat redirects output (a redirection to $Ticket.path writes the live ticket)")
        u = re.sub(r"\s+", "", "\n".join(body("Update-VenueTicket"))).lower()
        call = "write-venueticketatomic-path$ticket.path-bytes("
        self.assertEqual((u.count("write"), u.count(call)), (1, 1), "the heartbeat writes other than by exactly one Write-VenueTicketAtomic of its own ticket")
        self.assertEqual(u.count(self.UPDATER_READ_OPEN), 1, "the heartbeat's read of the ticket changed")
        for token, n in (("open", 2), ("filemode]", 1), ("fileaccess]", 1), ("::new(", 2)):   # every one inside the read open, or the reader's [IO.StreamReader] / [Text.UTF8Encoding]
            self.assertEqual(u.count(token), n, f"the heartbeat opens or builds something besides its one read of the ticket ({token})")
        self.assertEqual(u.count("[io.streamreader]::new(") + u.count("[text.utf8encoding]::new("), 2, "the heartbeat builds a stream other than its reader")
        for bad in ("truncate", "setlength", "append", "::move(", "::replace(", "::copy(", "::create", "-item", "-content", "out-file", "filestream", "fileinfo", "new-object",
                    "invoke-", "iex", "psboundparameters", "executioncontext", "get-variable", "scriptblock", "&$", ".invoke("):
            self.assertNotIn(bad, u, f"the heartbeat writes the ticket outside the atomic writer ({bad})")

    # Adversary e5e14112 A01-A04 (one class): the pins above certify FRAGMENTS (the writer's lines, an allowlist of what the heartbeat calls) while the race's verdict rests on
    # code outside them: a reassignment of $Ticket before the pinned call (A01), the body of an allowed callee (A02: ConvertTo-VenueTicketBytes), the order of the census in
    # Request-VenueClaim (A03), a duplicated claim attempt under another name (A04). No allowlist of shapes can close that class, so the race now runs ONLY the code it was
    # reviewed for: every function reachable (by command name, from the five the race scripts call) is pinned by the SHA-256 of its comment-free code, and so is the module's
    # top-level code (all but Export-ModuleMember and plain assignments of an inert value to a variable no pinned function names). A change to any of them fails here, naming
    # each changed function: re-review this race for it, then update REVIEWED_RACE_CLOSURE. What runs at import (a dot-sourced helper, an alias) is checked in each race child
    # after its import by resolve_check(): each pinned name resolves to its one definition in the imported file, each other command to a built-in cmdlet (git: an application).
    RACE_ROOTS = ("New-VenueTicket", "Update-VenueTicket", "Request-VenueClaim", "Release-VenueClaim", "Write-VenueTicketAtomic")
    REVIEWED_RACE_CLOSURE = {   # name -> first 16 hex of the SHA-256 of its comment-free code (VenueChain.psm1 as of fork/master 90ea6088 / this card's r7)
        "convertto-venueticketbytes": "20845AE31566354A", "convertto-venueticketphase": "EB8DB637B004AA4D", "convertto-venueutc": "1B6E71D5AB8308F7",
        "enter-venueticketlock": "E425C91F0EEE744B", "exit-venueticketlock": "9FA4E4D6C96719BC", "find-venueownticket": "C32D6539A05F6012",
        "get-venuebackoffms": "33D45D6D16F164D5", "get-venueclaim": "BEDD75EB17A8A637", "get-venueclaimpath": "632554A6B176EFBE",
        "get-venueclaimstalereason": "866B809F9D27DA8F", "get-venuemainroot": "5955D6E135240C4D", "get-venueprocessstartutc": "613169F2DB4C86E5",
        "get-venueprocesstreehelpersource": "25AC35C10B62F9A3",   # called by the import (adversary a407c540 A1)
        "get-venuerowphase": "24F1F2953230D197", "get-venuesettledlive": "87E6C35ED79DDC7F", "get-venueticketdir": "80D2AC74211F3FBF",
        "get-venueticketnamekey": "C6A176FF21875857", "get-venuetickets": "BCC844717F28B803", "get-venueticketstalereason": "868ED9B3B43B5683",
        "invoke-venueclaimattempt": "A09889FD0369F92F", "new-venueticket": "A4216AE141AF5082", "read-venueclaimfile": "923079C163AF1970",
        "release-venueclaim": "0BAA6A714D757745", "remove-venueclaimifunchanged": "04951AF9191B05E3", "remove-venueorphantickettemps": "6E021E349FF96FEC",
        "remove-venueticketfile": "D3E5D2AB5F0B8327", "request-venueclaim": "C0F8C2EC28E988D9", "resolve-venuenow": "8C22BF2A2EF5B31D",
        "select-venuehead": "28E1E578443C3EC1", "test-venueadoptedbyname": "8CA037859DCB5396", "test-venueownticketrow": "44E7E982EDFACDCB",
        "test-venueticketphaseready": "8BBBEBA8CE70027D", "update-venueticket": "DE873FB6D4552663", "write-venueticketatomic": "F73101C5E355A0F1",
        "<top level>": "7F5D86049C1496A4",
    }
    REVIEWED_RACE_CLOSURE_SHA256 = "FA2CF24592B4364E1F79E9DA5720FE327225BE291065B9E2ADC9DC3475720995"
    # adversary a407c540 A1: the import dot-sources text that a pinned reader takes from a sibling file (AttrCudaArtifacts.psm1); that TEXT is pinned too, checked in each
    # race child after its import (reader -> first 16 hex of the SHA-256 of its output joined by newlines)
    REVIEWED_IMPORT_TEXT = {"get-venueprocesstreehelpersource": "31DE893C2C07C614"}
    CLOSURE_PROBE = r"""
$bytes = [IO.File]::ReadAllBytes(@@FILE@@); $text = [Text.UTF8Encoding]::new($false).GetString($bytes); $tokens = $null; $errs = $null
$ast = [System.Management.Automation.Language.Parser]::ParseInput($text, [ref]$tokens, [ref]$errs)
$comments = @($tokens | Where-Object { $_.Kind -eq 'Comment' })
function Get-Code([int]$s, [int]$e) {
    $sb = [Text.StringBuilder]::new(); $pos = $s
    foreach ($t in $comments) { if ($t.Extent.StartOffset -ge $s -and $t.Extent.EndOffset -le $e) { [void]$sb.Append($text, $pos, $t.Extent.StartOffset - $pos); $pos = $t.Extent.EndOffset } }
    [void]$sb.Append($text, $pos, $e - $pos)
    @($sb.ToString() -split "\r?\n" | ForEach-Object { $_.Trim() } | Where-Object { $_ }) -join "`n"
}
function Get-Sha([string]$s) { [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.UTF8Encoding]::new($false).GetBytes($s))) }
$isFn = { param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] }
$isCmd = { param($a) $a -is [System.Management.Automation.Language.CommandAst] }
$defs = @{}
foreach ($f in $ast.FindAll($isFn, $true)) { $k = $f.Name.ToLowerInvariant(); if (-not $defs.ContainsKey($k)) { $defs[$k] = [System.Collections.Generic.List[object]]::new() }; $defs[$k].Add($f) }
$closure = [System.Collections.Generic.SortedSet[string]]::new([StringComparer]::Ordinal); $queue = [System.Collections.Generic.Queue[string]]::new()
foreach ($r in @@ROOTS@@) { $queue.Enqueue($r.ToLowerInvariant()) }
# adversary a407c540 A1: what runs at IMPORT is a root too. Every command named outside every function definition (a top-level statement, any named block) is followed, so
# a function the import calls (Get-VenueProcessTreeHelperSource at the dot-source) is pinned like the race's own.
function Test-InFunction($a) { for ($p = $a.Parent; $null -ne $p; $p = $p.Parent) { if ($p -is [System.Management.Automation.Language.FunctionDefinitionAst]) { return $true } }; $false }
foreach ($c in $ast.FindAll($isCmd, $true)) { if (-not (Test-InFunction $c)) { $cn = $c.GetCommandName(); if ($cn) { $queue.Enqueue($cn.ToLowerInvariant()) } } }
$external = [System.Collections.Generic.SortedSet[string]]::new([StringComparer]::Ordinal); $names = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
while ($queue.Count) {
    $n = $queue.Dequeue(); if (-not $defs.ContainsKey($n)) { [void]$external.Add($n); continue }; if (-not $closure.Add($n)) { continue }
    foreach ($f in $defs[$n]) {
        foreach ($c in $f.FindAll($isCmd, $true)) { $cn = $c.GetCommandName(); if ($cn) { $queue.Enqueue($cn.ToLowerInvariant()) } }
        foreach ($v in $f.FindAll({ param($a) $a -is [System.Management.Automation.Language.VariableExpressionAst] }, $true)) { [void]$names.Add($v.VariablePath.UserPath -replace '^(script|global|local|private):', '') }
    }
}
$res = [ordered]@{ sha256 = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes)); errors = @($errs).Count; closure = [ordered]@{}; counts = [ordered]@{}; external = @($external) }
$all = [Text.StringBuilder]::new()
foreach ($n in $closure) {
    if ($defs[$n].Count -ne 1) { $res.counts[$n] = $defs[$n].Count; continue }
    $code = Get-Code $defs[$n][0].Extent.StartOffset $defs[$n][0].Extent.EndOffset
    $res.closure[$n] = (Get-Sha $code).Substring(0, 16); [void]$all.Append($n).Append([char]0).Append($code).Append([char]0)
}
# adversary a407c540 A2: the top level is the WHOLE file minus what is provably left out (a clean {} block, a param block, a using statement or any block kind a later
# PowerShell adds is code like any other), never a walk of the blocks this probe knows. Left out: each function defined as a statement of a top-level block (the pinned ones
# are hashed on their own above; one the import calls is a root, so it is pinned too), and the inert statements below.
$skip = [System.Collections.Generic.List[object]]::new()
$tops = @($ast.FindAll({ param($a) $a.Parent -is [System.Management.Automation.Language.NamedBlockAst] -and $a.Parent.Parent -eq $ast }, $true))
foreach ($s in $tops) {
        if (& $isFn $s) { $skip.Add($s.Extent); continue }
        # adversary 97fbcc38 A1/A2: a statement is left out ONLY when it can run nothing: every node of it is of an inert kind (an ALLOWLIST of node types, so a $(...) in an
        # export list or an assignment nested in an assignment is never inert). (1) Export-ModuleMember -Function <bare names>; (2) $Venue<Name> = <literal> (a constant, a
        # single-quoted string, $null/$true/$false, or an array of those), for a name no pinned function names (a preference variable such as $ErrorActionPreference or $OFS
        # changes the pinned code's behaviour, so only the module's own Venue* names qualify).
        $nodes = @($s.FindAll({ param($a) $true }, $true))
        $kinds = @($nodes | ForEach-Object { $_.GetType().Name } | Sort-Object -Unique)
        if ($s -is [System.Management.Automation.Language.PipelineAst] -and $s.PipelineElements.Count -eq 1 -and (& $isCmd $s.PipelineElements[0]) -and $s.PipelineElements[0].InvocationOperator -eq 'Unknown' -and
            [string]$s.PipelineElements[0].GetCommandName() -ceq 'Export-ModuleMember' -and @($kinds | Where-Object { $_ -notin 'PipelineAst', 'CommandAst', 'CommandParameterAst', 'StringConstantExpressionAst', 'ArrayLiteralAst' }).Count -eq 0 -and
            @($nodes | Where-Object { $_ -is [System.Management.Automation.Language.CommandParameterAst] -and $_.ParameterName -cne 'Function' }).Count -eq 0 -and
            @($nodes | Where-Object { $_ -is [System.Management.Automation.Language.StringConstantExpressionAst] -and $_.StringConstantType -ne 'BareWord' }).Count -eq 0) { $skip.Add($s.Extent); continue }
        if ($s -is [System.Management.Automation.Language.AssignmentStatementAst] -and $s.Operator -eq 'Equals' -and $s.Left -is [System.Management.Automation.Language.VariableExpressionAst] -and
            ($s.Left.VariablePath.UserPath -replace '^script:', '') -match '^Venue[A-Za-z0-9]+$' -and -not $names.Contains(($s.Left.VariablePath.UserPath -replace '^script:', ''))) {
            $rnodes = @($s.Right.FindAll({ param($a) $true }, $true))
            $inert = @($rnodes | Where-Object { $_.GetType().Name -notin 'CommandExpressionAst', 'PipelineAst', 'StatementBlockAst', 'ArrayExpressionAst', 'ArrayLiteralAst', 'ConstantExpressionAst', 'StringConstantExpressionAst', 'VariableExpressionAst' }).Count -eq 0 -and
                      @($rnodes | Where-Object { $_ -is [System.Management.Automation.Language.VariableExpressionAst] -and $_.VariablePath.UserPath -notin 'null', 'true', 'false' }).Count -eq 0 -and
                      @($rnodes | Where-Object { $_ -is [System.Management.Automation.Language.StringConstantExpressionAst] -and $_.StringConstantType -notin 'SingleQuoted', 'SingleQuotedHereString' }).Count -eq 0
            if ($inert) { $skip.Add($s.Extent) }
        }
}
$top = [System.Collections.Generic.List[string]]::new(); $pos = 0
foreach ($x in @($skip | Sort-Object StartOffset)) { if ($x.StartOffset -gt $pos) { $top.Add((Get-Code $pos $x.StartOffset)) }; $pos = [Math]::Max($pos, $x.EndOffset) }
$top.Add((Get-Code $pos $text.Length))
$topCode = @($top | Where-Object { $_ }) -join "`n---`n"
$res.closure['<top level>'] = (Get-Sha $topCode).Substring(0, 16); [void]$all.Append('<top level>').Append([char]0).Append($topCode)
$res.digest = Get-Sha $all.ToString()
$res | ConvertTo-Json -Compress -Depth 5
"""

    @staticmethod
    def psq(value) -> str:
        """value as a PowerShell single-quoted literal: every quote character PowerShell ends such a literal on (' and the typographic single quotes) doubled (adversary
        e5e14112 A14: a TEMP under C:\\Users\\O'Brien changed the generated scripts' token boundaries)."""
        s = str(value)
        for q in ("'", "\u2018", "\u2019", "\u201a", "\u201b"):
            s = s.replace(q, q + q)
        return "'" + s + "'"

    def race_closure(self, src: str) -> dict:
        """The closure probe's result for src (bytes read once by the child and checked against src's own SHA-256, as pin_ticket_writers does)."""
        import hashlib
        data = src.encode("utf-8")
        f = self.case / f"closure-{len(list(self.case.glob('closure-*.psm1')))}.psm1"
        f.write_bytes(data)
        script = self.CLOSURE_PROBE.replace("@@FILE@@", self.psq(f)).replace("@@ROOTS@@", ", ".join(self.psq(r) for r in self.RACE_ROOTS))
        out = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True, timeout=120)
        self.assertEqual(out.returncode, 0, f"the closure probe failed:\n{out.stdout}\n{out.stderr}")
        parsed = self.last_json(out.stdout, f"the closure probe ({out.stderr})")
        self.assertEqual(parsed.get("sha256"), hashlib.sha256(data).hexdigest().upper(), "the closure probe parsed other bytes than the source it was given")
        self.assertEqual(parsed.get("errors"), 0, "the module does not parse")
        return parsed

    def pin_race_closure(self, src: str) -> dict:
        """Refuse src unless every function the race runs, and the module's top-level code, is the code this race test was reviewed for (adversary e5e14112 A01-A04)."""
        parsed = self.race_closure(src)
        self.assertEqual(parsed["counts"], {}, "a function the race runs is defined more than once in the module (a later definition replaces the reviewed one)")
        got, want = parsed["closure"], self.REVIEWED_RACE_CLOSURE
        changed = sorted(n for n in set(got) | set(want) if got.get(n) != want.get(n))
        self.assertEqual(changed, [], f"the FIFO race runs code it was not reviewed for: re-review the race for each of these, then update REVIEWED_RACE_CLOSURE "
                                      f"(and REVIEWED_RACE_CLOSURE_SHA256) to {got} / {parsed['digest']}")
        self.assertEqual(parsed["digest"], self.REVIEWED_RACE_CLOSURE_SHA256, "the closure's combined digest changed")
        return parsed

    def resolve_check(self, closure: dict) -> str:
        """PowerShell for a race child, run right after its Import-Module: inside the module's scope every pinned function name resolves to its ONE definition in the imported
        file, and every other command the pinned code names to a built-in cmdlet (git: an application); in the caller's scope each root resolves to the module's function. A
        helper dot-sourced at import, an alias or a same-named function anywhere fails the child (adversary e5e14112 A01-A04: what runs is what was pinned)."""
        fns = ", ".join(self.psq(n) for n in sorted(closure["closure"]) if n != "<top level>")
        ext = ", ".join(self.psq(n) for n in closure["external"]) or "@()"
        roots = ", ".join(self.psq(r) for r in self.RACE_ROOTS if r != "Write-VenueTicketAtomic")   # what the race scripts call by name (the writer is private: reached from Update-VenueTicket)
        return (
            f"$fifoMod = @(Get-Module -Name {self.psq(MODULE.stem)})\n"
            "if ($fifoMod.Count -ne 1) { throw \"FIFO_RACE_RESOLVE $($fifoMod.Count) modules named VenueChain are loaded\" }\n"
            "$fifoBad = @(& $fifoMod[0] { param($Fns, $Ext, $Imports)\n"
            "    foreach ($kv in $Imports.GetEnumerator()) {   # adversary a407c540 A1: the text the import dot-sourced (read through its pinned reader) is the reviewed text\n"
            "        $h = 'UNREADABLE'; try { $h = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.UTF8Encoding]::new($false).GetBytes(((& $kv.Key) -join \"`n\")))).Substring(0, 16) } catch { $h = 'UNREADABLE' }\n"
            "        if ($h -cne $kv.Value) { \"import $($kv.Key) $h\" }\n"
            "    }\n"
            "    $file = $ExecutionContext.SessionState.Module.Path; $t = $null; $e = $null\n"
            "    $a = [System.Management.Automation.Language.Parser]::ParseFile($file, [ref]$t, [ref]$e)\n"
            "    foreach ($n in $Fns) {\n"
            "        $defs = @($a.FindAll({ param($x) $x -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $x.Name -ieq $n }, $true))\n"
            "        $c = @(Get-Command -Name $n -ErrorAction SilentlyContinue)\n"
            "        if ($defs.Count -ne 1 -or $c.Count -ne 1 -or $c[0].CommandType -ne 'Function' -or $c[0].ScriptBlock.File -cne $file -or $c[0].ScriptBlock.Ast.Extent.StartOffset -ne $defs[0].Extent.StartOffset) { \"function $n\" }\n"
            "    }\n"
            "    foreach ($n in $Ext) {\n"
            "        $c = @(Get-Command -Name $n -ErrorAction SilentlyContinue)\n"
            "        if ($n -ceq 'git') { if ($c.Count -lt 1 -or $c[0].CommandType -ne 'Application') { \"command $n\" } }\n"
            "        elseif ($c.Count -ne 1 -or $c[0].CommandType -ne 'Cmdlet' -or [string]$c[0].ModuleName -notlike 'Microsoft.PowerShell.*') { \"command $n\" }\n"
            "    }\n"
            f"}} @({fns}) @({ext}) @{{ {'; '.join(f'{self.psq(k)} = {self.psq(v)}' for k, v in sorted(self.REVIEWED_IMPORT_TEXT.items()))} }})\n"
            f"foreach ($n in @({roots})) {{ $c = @(Get-Command -Name $n -ErrorAction SilentlyContinue); if ($c.Count -ne 1 -or $c[0].CommandType -ne 'Function' -or $c[0].ScriptBlock.File -cne $fifoMod[0].Path) {{ $fifoBad += \"root $n\" }} }}\n"
            "if ($fifoBad.Count) { throw \"FIFO_RACE_RESOLVE the race would run other code than the pinned: $($fifoBad -join ', ')\" }\n")

    def test_the_writer_pin_refuses_every_in_place_write_of_the_live_ticket_in_any_spelling(self) -> None:
        # adversary c6d64879 A2 (and a5b270cc A3): each of these writes the LIVE ticket before (or beside) the one rename, or publishes an unflushed temp; the pin must refuse
        # every one, and accept the shipped module. In memory: the pin is what the race test checks before it builds its copy.
        src = MODULE.read_text(encoding="utf-8")
        self.pin_ticket_writers(src)
        move, publish = "        [IO.File]::Move($tmp, $Path, $true)", "            try { Write-VenueTicketAtomic -Path $Ticket.path"
        mutants = {
            "writer: in-place FileStream Truncate of the live path, by a substring of the temp's name":
                (move, "        $live = [IO.FileStream]::new($tmp.Substring(0, $tmp.Length - 37), [IO.FileMode]::Truncate, [IO.FileAccess]::Write, [IO.FileShare]::Read); "
                       "$live.Write($Bytes, 0, $Bytes.Length); $live.Flush(); $live.Dispose()\n"),
            "writer: WriteAllBytes by $PSBoundParameters['Path']": (move, "        [IO.File]::WriteAllBytes($PSBoundParameters['Path'], $Bytes)\n"),
            "writer: lower-case spelling of the same rename": None,
            "writer: Flush($false)": None,
            "writer: a live write hidden from a regex comment stripper by '# <#' ... '# #>'": None,
            "writer: a second definition later in the module": None,
            "updater: $Ticket.path opened with lower-case [io.fileaccess]::write": (publish, "            $live = [io.filestream]::new($Ticket.path, [io.filemode]::truncate, [io.fileaccess]::write); $live.Dispose()\n"),
            "updater: File.Open with enum names given as strings": (publish, "            [IO.File]::Open($Ticket.path, 'Truncate', 'Write').Dispose()\n"),
            "updater: File.Open with numeric enums": (publish, "            [IO.File]::Open($Ticket.path, 5, 2).Dispose()\n"),
            "updater: WriteAllBytes in another case": (publish, "            [io.file]::WRITEALLBYTES($ticket.PATH, [byte[]]@())\n"),
            "updater: Set-Content": (publish, "            Set-Content -LiteralPath $Ticket.path -Value ''\n"),
            # adversary c7c28256 A2: an alias, a computed '&' call and a redirection write the live ticket without any refused spelling
            "updater: the alias ac (Add-Content)": (publish, "            ac -LiteralPath $Ticket.path -Value ' '\n"),
            "updater: '&' with a computed command name": (publish, "            & ('Add-' + 'Content') -LiteralPath $Ticket.path -Value ' '\n"),
            "updater: a redirection to the live ticket": (publish, "            ' ' >> $Ticket.path\n"),
            "updater: a method with a computed name": (publish, "            [IO.File]::('Append' + 'AllText')($Ticket.path, ' ')\n"),
            # adversary c7c28256 A1: code on the closing-brace line or the opening line was dropped with it
            "writer: an append on its closing-brace line": None,
            "writer: a write on its opening line": None,
            "updater: an append on its closing-brace line": None,
        }
        writer_close = "    } finally { if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue } }\n}\n"
        updater_close = "        } finally { Exit-VenueTicketLock $lock }\n    }\n    'BUSY'\n}\n"
        for name, edit in mutants.items():
            with self.subTest(name):
                if name == "writer: an append on its closing-brace line":   # adversary c7c28256 A1, the finding's exact input
                    self.assertEqual(src.count(writer_close), 1, "mutant anchor moved: the writer's closing lines")
                    mut = src.replace(writer_close, writer_close[:-2] + "    [IO.File]::AppendAllText($Path, ' ') }\n")
                elif name == "writer: a write on its opening line":
                    self.assertEqual(src.count("function Write-VenueTicketAtomic {\n"), 1, "mutant anchor moved: the writer's opening line")
                    mut = src.replace("function Write-VenueTicketAtomic {\n", "function Write-VenueTicketAtomic { [IO.File]::AppendAllText($Path, ' ')\n")
                elif name == "updater: an append on its closing-brace line":
                    self.assertEqual(src.count(updater_close), 1, "mutant anchor moved: the heartbeat's closing lines")
                    mut = src.replace(updater_close, updater_close[:-2] + "    [IO.File]::AppendAllText($Ticket.path, ' ') }\n")
                elif name == "writer: a live write hidden from a regex comment stripper by '# <#' ... '# #>'":   # adversary 973451be A1
                    tail = "try { $fs.Write($Bytes, 0, $Bytes.Length); $fs.Flush($true) } finally { $fs.Dispose() }\n"
                    self.assertEqual(src.count(tail), 1, "mutant anchor moved: the writer's flush line")
                    mut = src.replace(tail, tail[:-1] + "   # <#\n        [IO.File]::WriteAllBytes($Path, $Bytes)\n        # #>\n")
                elif name == "writer: a second definition later in the module":
                    mut = src + "\nfunction Write-VenueTicketAtomic { param([string]$Path, [byte[]]$Bytes) [IO.File]::WriteAllBytes($Path, $Bytes) }\n"
                elif name == "writer: Flush($false)":
                    flush = "try { $fs.Write($Bytes, 0, $Bytes.Length); $fs.Flush($true) }"
                    self.assertEqual(src.count(flush), 1, "mutant anchor moved: the writer's flush")
                    mut = src.replace(flush, flush.replace("Flush($true)", "Flush($false)"))
                elif name == "writer: lower-case spelling of the same rename":
                    mut = src.replace(move, move.lower())
                else:
                    anchor, insert = edit
                    self.assertEqual(src.count(anchor), 1, f"mutant anchor moved: {anchor!r}")
                    mut = src.replace(anchor, insert + anchor)
                self.assertNotEqual(mut, src)
                with self.assertRaises(AssertionError, msg=f"the writer pin accepted: {name}"):
                    self.pin_ticket_writers(mut)
        # adversary c7c28256 A3, the finding's input: the Flush($false) mutant is given to the pin, and a second writer replaces the pin's scratch file with the unmodified module
        # before the child reads it. The pin must refuse: it certifies only the bytes it was given.
        from unittest import mock
        flush = "try { $fs.Write($Bytes, 0, $Bytes.Length); $fs.Flush($true) }"
        mut = src.replace(flush, flush.replace("Flush($true)", "Flush($false)"))
        real_write = Path.write_bytes
        def replaced_after_write(path: Path, data: bytes) -> int:
            n = real_write(path, data)
            if path.name.startswith("pin-"):
                real_write(path, src.encode("utf-8"))   # the second writer
            return n
        with mock.patch.object(Path, "write_bytes", replaced_after_write):
            with self.assertRaises(AssertionError, msg="the pin certified a replaced scratch file"):
                self.pin_ticket_writers(mut)

    def test_the_stall_watch_fails_a_child_with_no_progress_for_its_bound_whatever_the_probe_and_nap_cost(self) -> None:
        # TIMING-BOUND-SWEEP (r5, adversary c6d64879 A3): stall_watch with a fake clock, over (gap without progress) x look cost x poll-sleep cost, in two shapes: the gap runs from the
        # start (a child stuck before its first progress, the A3 input) or follows progress seen 10 s in. The child ends 1 s after the last progress. Per point: a gap that fits with
        # one look and one nap to spare inside the bound never stalls; a gap of the bound or more (plus that slack when it follows progress) always stalls, never before the bound
        # has run from the last progress and at most three looks and naps after it; and the looks stay bounded.
        bound = self.STALL_BOUND
        gaps = (0.5, 60.0, 120.0, bound - 10, bound - 5.68, bound - 1, bound - 0.01, bound, bound + 0.01, bound + 1, bound + 5.68, bound + 10, 2 * bound)
        bad, n = [], 0
        for lead in (0.0, 10.0):
            for probe in self.SWEEP_PROBE:
                for nap in self.SWEEP_NAP:
                    for gap in gaps:
                        events = ([lead] if lead else []) + [lead + gap]
                        end = events[-1] + 1.0
                        now, looks = [0.0], [0]
                        def progress(events=events, now=now, looks=looks, probe=probe) -> int:
                            now[0] += probe
                            looks[0] += 1
                            return sum(1 for e in events if e <= now[0])
                        def nap_(_sec: float, now=now, nap=nap) -> None:
                            now[0] += nap
                        stalled = self.stall_watch(progress, lambda now=now: now[0], nap_, lambda now=now, end=end: now[0] < end, bound, 0.0, 0, run=self.fake_run(now))
                        n += 1
                        # the window opens at t0 = 0 (the start), or at the START of the look that saw the lead progress, in [lead - probe, lead + nap): D <= lead + slack + bound
                        # (slack = one nap after progress). A look is given up AT D, so the first liveness check at or past D is at most one nap after it (adversary c7c28256 A4/A5)
                        slack = nap if lead else 0.0
                        if gap + 2 * probe + nap < bound - 1e-6 and stalled:
                            bad.append(("stalled although progress came in time", lead, probe, nap, gap))
                        if gap >= bound + slack and gap + 1.0 > bound + slack + nap + 1e-6 and not stalled:   # alive (it ends 1 s after the gap) at every check up to D + nap
                            bad.append(("no stall although no progress for the bound", lead, probe, nap, gap))
                        if stalled and not (lead + bound - (probe if lead else 0.0) - 1e-6 <= now[0] <= lead + bound + slack + nap + 1e-6):
                            bad.append(("the stall was called at the wrong time", lead, probe, nap, gap, now[0]))
                        if stalled and not now[0] < end:
                            bad.append(("a child seen ended was called stalled", lead, probe, nap, gap, now[0]))
                        if looks[0] > (end + bound) / (probe + nap) + 4:
                            bad.append(("looked without bound", lead, probe, nap, gap, looks[0]))
        self.assertEqual(n, 2 * len(self.SWEEP_PROBE) * len(self.SWEEP_NAP) * len(gaps))
        # adversary 973451be A2: launched at t=0, the first look returns unchanged at t=241, the child exits at t=242: a stall (the slow first look counts against the bound)
        now = [0.0]
        def slow_first(now=now) -> int:
            now[0] += 241.0 if now[0] == 0.0 else 0.01
            return 0
        self.assertTrue(self.stall_watch(slow_first, lambda: now[0], lambda _s: now.__setitem__(0, now[0] + 0.1), lambda: now[0] < 242.0, bound, 0.0, 0),
                        "a first look that returned past the bound restarted the stall window")
        # and a look that never returns is a stall too: run_by gives up on it at its deadline
        gate = threading.Event()
        with self.assertRaises(TimeoutError):
            self.run_by(lambda: gate.wait(), time.monotonic, time.monotonic() + 0.2)
        gate.set()
        self.assertEqual(len(bad), 0, f"the stall watch is wrong at {len(bad)} of {n} points: {bad}")

    @staticmethod
    def fake_run(now: list):
        """run(fn, clock, deadline) on a fake clock: no look starts at or past the deadline, and a look whose cost carries it past the deadline is given up AT the deadline."""
        def run(fn, clock, deadline: float):
            if clock() >= deadline:
                raise TimeoutError("past the deadline before the look")
            v = fn()
            if now[0] >= deadline:   # adversary e5e14112 A07: as run_by, a value that ENDED at or past the deadline is refused
                now[0] = deadline
                raise TimeoutError("the look did not return before the deadline")
            return v
        return run

    def test_every_look_launch_write_and_teardown_of_the_race_runs_by_its_deadline(self) -> None:
        # adversary c7c28256 A4-A8, each finding's own input, on fake clocks and fake children (no real sleep)
        bound = self.STALL_BOUND
        # A4: the readiness look starts at 59.9 s and would return true at 119.9 s: it is given 0.1 s, and the wait fails AT 60 s
        now = [0.0]
        costs = iter([59.9, 60.0])
        def ready_look() -> bool:
            now[0] += next(costs)
            return now[0] >= 119.9
        self.assertEqual(self.hang_wait(ready_look, lambda: now[0], lambda _s: None, t0=0.0, run=self.fake_run(now)), (False, True), "a look past the bound counted")
        self.assertLessEqual(now[0], self.HANG_BOUND, "the readiness look was given a fresh full allowance at 59.9 s")
        # A4 (stall): a look started at 239.9 s with a 240 s allowance would return at 479.9 s: it is given up at 240 s, and the live child is a stall there
        now = [0.0]
        costs = iter([239.9, 240.0, 0.0])
        def stall_look() -> int:
            now[0] += next(costs)
            return 0
        self.assertTrue(self.stall_watch(stall_look, lambda: now[0], lambda _s: None, lambda: True, bound, 0.0, 0, run=self.fake_run(now)))
        self.assertLessEqual(now[0], bound, "the stall look was given a fresh full allowance at 239.9 s")
        # and run_by itself: a call is never started at or past its deadline, and a worker started late by the scheduler never makes its call
        calls = []
        with self.assertRaises(TimeoutError):
            self.run_by(lambda: calls.append(1), lambda: 60.0, 60.0)
        late_clock = iter([59.0, 61.0, 61.0, 61.0, 61.0])
        with self.assertRaises(TimeoutError):
            self.run_by(lambda: calls.append(1), lambda: next(late_clock), 60.0)
        self.assertEqual(calls, [], "a call ran at or past its deadline")
        # A5, schedule 1: a look starts at 239.9 s, the child exits at 239.95 s, the look would return at 240.1 s: the child exited in time, so it is NOT a stall (with or without
        # the deadline runner: a late look never short-circuits the liveness check)
        for run in (None, self.fake_run):
            now = [0.0]
            costs = iter([239.9, 0.2, 0.0])
            def exit_look() -> int:
                now[0] += next(costs)
                return 0
            self.assertFalse(self.stall_watch(exit_look, lambda: now[0], lambda _s: None, lambda: now[0] < 239.95, bound, 0.0, 0, run=run and run(now)),
                             "a child that exited before the deadline was called stalled")
        # A6: the baseline look returns at 239.9 s and each log open costs 0.11 s: the waiter is NOT started (the launch is at 240.12 s, past the deadline)
        now, started = [239.9], []
        def open_logs() -> tuple:
            now[0] += 0.22
            return ()
        with self.assertRaises(TimeoutError):
            self.launch_by(lambda: now[0], bound, open_logs, lambda *logs: started.append(now[0]), lambda _p: None)
        self.assertEqual(started, [], "a child was started past the launch-inclusive deadline")
        # A7: a stop-file create (or a log read) that never returns is given up at its deadline, and an unreadable log is named, never waited on
        gate = threading.Event()
        t = time.monotonic()
        with self.assertRaises(TimeoutError):
            self.run_by(gate.wait, time.monotonic, t + 0.2)
        from unittest import mock
        with mock.patch.object(Path, "read_text", lambda *_a, **_k: gate.wait()):
            self.assertIn("did not return within 0.2 s", self.read_log(self.case / "stuck.log", limit=0.2))
        gate.set()
        self.assertLess(time.monotonic() - t, 30.0)
        # A8: the first child's kill raises PermissionError and the second is still running: both are visited, every wait is bounded, and the teardown names the failure
        class FakeChild:
            def __init__(self, pid: int, kill_error: bool) -> None:
                self.pid, self.kill_error, self.killed, self.waits = pid, kill_error, False, []
            def poll(self):
                return None
            def kill(self) -> None:
                if self.kill_error:
                    raise PermissionError("access denied")
                self.killed = True
            def wait(self, timeout=None) -> int:
                self.waits.append(timeout)
                if timeout is None:
                    raise AssertionError("an unbounded wait on a child pending on I/O")
                if not self.killed:
                    raise subprocess.TimeoutExpired("pwsh", timeout)
                return 1
        bad_child, good_child = FakeChild(1, True), FakeChild(2, False)
        saved, self._children = self._children, [bad_child, good_child]
        try:
            with self.assertRaises(AssertionError) as cm:
                self.tearDown()
        finally:
            self._children = saved
            with self._own_lock:   # the manual tearDown closed the case; the real one runs after this test
                self._closed = False
        self.assertTrue(good_child.killed, "a kill that raised left a later child running")
        self.assertNotIn(None, bad_child.waits + good_child.waits, "a teardown wait had no timeout")
        self.assertIn("pid 1: kill failed", str(cm.exception))
        self.assertIn("pid 1: still running", str(cm.exception))

    def test_the_race_runs_only_the_code_it_was_reviewed_for(self) -> None:
        # adversary e5e14112 A01-A04, each finding's own input: every one keeps the writer pin and the allowlist green (RED on e5e14112: red_harness_r7.py), and the closure
        # pin refuses every one by naming the function it changed. The shipped module passes. Then the import-time half: an alias that shadows a command the pinned code runs
        # fails the child's resolve check.
        src = MODULE.read_text(encoding="utf-8")
        shipped = self.pin_race_closure(src)
        self.assertEqual(sorted(shipped["closure"]), sorted(self.REVIEWED_RACE_CLOSURE))
        publish = "            try { Write-VenueTicketAtomic -Path $Ticket.path"
        census = "    $line = Get-VenueTickets -Venue $Venue -ClaimDir $ClaimDir -NowUtc $now\n"
        removed = "    $removed = [System.Collections.Generic.List[object]]::new()\n"
        attempt_fn = re.search(r"(?ms)^function Invoke-VenueClaimAttempt \{.*?^\}\n", src)
        self.assertIsNotNone(attempt_fn, "mutant anchor moved: Invoke-VenueClaimAttempt")
        attempt_call = re.search(r"(?m)^( +)\$\w+ = Invoke-VenueClaimAttempt @attemptArgs", src)
        self.assertIsNotNone(attempt_call, "mutant anchor moved: the claim attempt call")
        dup = attempt_fn.group(0).replace("function Invoke-VenueClaimAttempt {", "function Invoke-VenueClaimPreflightAttempt {", 1).replace("    $path = Get-VenueClaimPath", "\n    $path = Get-VenueClaimPath", 1)
        for anchor in (publish, census, removed, "function ConvertTo-VenueTicketBytes($Fields) { "):
            self.assertEqual(src.count(anchor), 1, f"mutant anchor moved: {anchor!r}")
        mutants = {
            "A01 $Ticket retargeted to a sidecar before the pinned writer call": (src.replace(publish, "            if ($BudgetSec -eq 0) { $Ticket = @{ path = $Ticket.path + '.shadow' } }\n" + publish), "update-venueticket"),
            "A02 the allowed serializer appends to the live ticket": (src.replace("function ConvertTo-VenueTicketBytes($Fields) { ", "function ConvertTo-VenueTicketBytes($Fields) { if ($Fields.runDir -ceq 'run-A' -and $null -ne $Ticket -and $Ticket.path) { [IO.File]::AppendAllText([string]$Ticket.path, ' ') }; "), "convertto-venueticketbytes"),
            "A03 the census moved before the waiter's hold": (src.replace(census, "").replace(removed, census + removed), "request-venueclaim"),
            "A04 a duplicated claim attempt outside the counted seam": (src.replace(attempt_fn.group(0), attempt_fn.group(0) + "\n" + dup).replace(
                attempt_call.group(0), f"{attempt_call.group(1)}$pre = Invoke-VenueClaimPreflightAttempt @attemptArgs\n{attempt_call.group(1)}if ($pre.granted) {{ [void](Release-VenueClaim -Venue $Venue -Nonce $pre.claim.nonce -ClaimDir $ClaimDir) }}\n" + attempt_call.group(0)), "request-venueclaim"),
            "a top-level alias that shadows a command the pinned code runs": (src + "\nSet-Alias -Name ConvertFrom-Json -Value Get-Date\n", "<top level>"),
            # adversary 97fbcc38 A1/A2, the findings' own inputs: code inside an export list, and an assignment nested in an excluded-looking one
            "97fbcc38 A1 code run inside the Export-ModuleMember list": (src + "\nExport-ModuleMember -Function $([IO.File]::WriteAllText((Join-Path $PSScriptRoot 'unreviewed.txt'), 'ran'); '*')\n", "<top level>"),
            "97fbcc38 A2 a pinned variable set inside another assignment": (src + "\n$fifoUnused = ($script:TicketSchema = 'mlv-app/venue-ticket/not-reviewed')\n", "<top level>"),
            "97fbcc38 A2 (sibling) the same inside a Venue* assignment": (src + "\n$script:VenueFifoUnused = @(($script:TicketSchema = 'x'))\n", "<top level>"),
            "97fbcc38 A2 (sibling) a preference variable the pinned code obeys": (src + "\n$script:ErrorActionPreference = 'SilentlyContinue'\n", "<top level>"),
            # adversary a407c540 A1/A2, the findings' own inputs: a write inside a function the IMPORT calls, and a clean {} block (code outside every block the probe walked)
            "a407c540 A1 a write in the function the import calls": (src.replace("    param([string]$Path = $script:VenueProcessTreeModulePath)\n",
                                                                                 "    param([string]$Path = $script:VenueProcessTreeModulePath)\n    [IO.File]::WriteAllText((Join-Path $PSScriptRoot 'unreviewed.txt'), 'ran')\n", 1),
                                                                     "get-venueprocesstreehelpersource"),
            "a407c540 A2 a clean {} block": ("end {\n" + src + "\n}\nclean { [IO.File]::WriteAllText((Join-Path $PSScriptRoot 'unreviewed-clean.txt'), 'ran') }\n", "<top level>"),
        }
        for name, (mut, changed) in mutants.items():
            with self.subTest(name):
                self.assertNotEqual(mut, src)
                with self.assertRaises(AssertionError, msg=f"the closure pin accepted: {name}") as cm:
                    self.pin_race_closure(mut)
                self.assertIn(changed, str(cm.exception))
        # and what the pin leaves out stays out: a new exported name and a new inert Venue* test seam (the module's usual top-level churn) keep the shipped fingerprint
        export = re.search(r"(?m)^Export-ModuleMember -Function ", src)
        self.assertIsNotNone(export, "anchor moved: the module's Export-ModuleMember line")
        benign = src.replace(export.group(0), export.group(0) + "Get-VenueFifoNotPinned, ", 1) + "\n$script:VenueTestFifoSeamMs = 0\n$script:VenueFifoNote = @('a', 'b', $null)\n"
        self.assertEqual(self.pin_race_closure(benign)["digest"], self.REVIEWED_RACE_CLOSURE_SHA256)
        # the import-time half: a command the pinned code names that resolves to anything but its built-in cmdlet (here a global alias set before the import) fails the child
        resolve = self.resolve_check(shipped)
        ok = self.ps(resolve + "[pscustomobject]@{ ok = $true } | ConvertTo-Json -Compress")
        self.assertEqual(ok, {"ok": True})
        f = self.scenario("[pscustomobject]@{ ok = $true } | ConvertTo-Json -Compress")
        f.write_text(f.read_text(encoding="utf-8").replace("$d = ", "Set-Alias -Name Test-Path -Value Get-Date -Scope Global\n" + resolve + "$d = ", 1), encoding="utf-8")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(f)], capture_output=True, text=True, timeout=120)
        self.assertNotEqual(r.returncode, 0, f"a shadowed Test-Path passed the resolve check:\n{r.stdout}")
        self.assertIn("FIFO_RACE_RESOLVE", r.stdout + r.stderr)
        self.assertIn("command test-path", r.stdout + r.stderr)
        # adversary a407c540 A1 (the import's dot-sourced text): a helper text other than the reviewed one fails the child (here the reviewed hash is changed instead of the file)
        saved = self.REVIEWED_IMPORT_TEXT
        self.REVIEWED_IMPORT_TEXT = {k: "0" * 16 for k in saved}
        try:
            wrong = self.resolve_check(shipped)
        finally:
            self.REVIEWED_IMPORT_TEXT = saved
        f = self.scenario("[pscustomobject]@{ ok = $true } | ConvertTo-Json -Compress")
        f.write_text(f.read_text(encoding="utf-8").replace("$d = ", wrong + "$d = ", 1), encoding="utf-8")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(f)], capture_output=True, text=True, timeout=120)
        self.assertNotEqual(r.returncode, 0, f"a dot-sourced helper text other than the reviewed one passed the resolve check:\n{r.stdout}")
        self.assertIn("import get-venueprocesstreehelpersource", r.stdout + r.stderr)

    def test_each_launch_result_and_teardown_of_the_race_is_refused_or_owned_past_its_deadline(self) -> None:
        # adversary e5e14112 A05-A09, A11, A14, each finding's own input on fake clocks and fake children (RED on e5e14112: red_harness_r7.py)
        # A07: deadline 60, the call starts at 59.9 and ENDS at 60.1 with a value: refused (and an exception ending past it is a timeout too)
        now = [59.9]
        def late_value() -> str:
            now[0] = 60.1
            return '{"held": {"1": "OK"}, "other": 0, "error": ""}'
        with self.assertRaises(TimeoutError):
            self.run_by(late_value, lambda: now[0], 60.0, join=lambda t, _s: t.join())
        now = [59.9]
        def late_error() -> None:
            now[0] = 60.1
            raise OSError("late")
        with self.assertRaises(TimeoutError):
            self.run_by(late_error, lambda: now[0], 60.0, join=lambda t, _s: t.join())
        # A05: logs ready at 59.9, Popen returns its child at 61.0: TimeoutError, and the child is OWNED (so the teardown stops it)
        now, owned = [59.9], []
        class Child:
            pid = 7
        child = Child()
        def popen_late(*_logs):
            now[0] = 61.0
            return child
        with self.assertRaises(TimeoutError):
            self.launch_by(lambda: now[0], 60.0, lambda: (), popen_late, owned.append, run=lambda fn, clock, deadline: self.run_by(fn, clock, deadline, join=lambda t, _s: t.join()))
        self.assertEqual(owned, [child], "a late launch's child was not owned")
        # A05 (blocked): a Popen that never returns is given up at the deadline (real clock, 0.2 s), and its child, when it does come back, is owned then
        gate, owned = threading.Event(), []
        def popen_blocked(*_logs):
            gate.wait()
            return child
        t = time.monotonic()
        with self.assertRaises(TimeoutError):
            self.launch_by(time.monotonic, t + 0.2, lambda: (), popen_blocked, owned.append)
        self.assertLess(time.monotonic() - t, 5.0)
        gate.set()
        # A06: Popen returns a live child and the first log's close raises: the child is owned before the close, and the second log is still closed
        class Log:
            def __init__(self, fail: bool) -> None:
                self.fail, self.closed = fail, False
            def close(self) -> None:
                self.closed = True
                if self.fail:
                    raise OSError("close failed")
        logs, owned = (Log(True), Log(False)), []
        with self.assertRaises(OSError):
            self.launch_by(time.monotonic, time.monotonic() + 30.0, lambda: logs, lambda *_l: child, owned.append)
        self.assertEqual(owned, [child], "a failed log close lost the started child")
        self.assertTrue(logs[1].closed, "a failed close skipped the next log's close")
        # A06 (case level): own() after tearDown stops the child at once
        class Live:
            pid, killed = 8, False
            def poll(self):
                return 0 if self.killed else None
            def kill(self) -> None:
                self.killed = True
            def wait(self, timeout=None) -> int:
                return 0
        saved = self._children
        self._children, late_child = [], Live()
        with self._own_lock:
            self._closed = True
        try:
            self.own(late_child)
        finally:
            with self._own_lock:
                self._closed = False
            self._children = saved
        self.assertTrue(late_child.killed, "a child owned after tearDown was left running")
        # adversary 97fbcc38 A4: a late child whose kill is refused and that stays alive is REPORTED, never discarded
        class Unkillable:
            pid = 11
            def poll(self):
                return None
            def kill(self) -> None:
                raise PermissionError("access denied")
            def wait(self, timeout=None) -> int:
                raise subprocess.TimeoutExpired("pwsh", timeout)
        saved = self._children
        self._children = []
        with self._own_lock:
            self._closed = True
        try:
            with self.assertRaises(AssertionError) as cm:
                self.own(Unkillable())
        finally:
            with self._own_lock:
                self._closed = False
            self._children = saved
        self.assertIn("pid 11: kill failed", str(cm.exception))
        # A09: a kill that takes 45 s and a child alive throughout: the teardown returns at 30 s; and a second teardown of the same list opens no second bound
        now = [0.0]
        class Slow:
            pid = 9
            def __init__(self) -> None:
                self.waits = []
            def wait(self, timeout=None) -> int:
                self.waits.append(timeout)
                now[0] += timeout
                raise subprocess.TimeoutExpired("pwsh", timeout)
        def kill_45(todo, clock, deadline) -> dict:   # every kill started at once; the 45 s one is given up AT the deadline
            now[0] = min(now[0] + 45.0, deadline)
            return {p.pid: "kill did not return by the teardown bound" for p in todo}
        slow, kids = Slow(), []
        kids.append(slow)
        problems = stop_children(kids, 30.0, lambda: now[0], kill_all=kill_45)
        self.assertLessEqual(now[0], 30.0, "the teardown ran past its one bound")
        self.assertEqual(kids, [], "the children stayed on the list for a second teardown")
        self.assertEqual(len(problems), 2)
        self.assertEqual(stop_children(kids, 30.0, lambda: now[0], kill_all=kill_45), [])
        self.assertEqual(slow.waits, [0.0], "a second bound was opened for the same child")
        # A09 (real threads): a kill that never returns holds neither the bound nor the other child's kill
        gate = threading.Event()
        class Stuck:
            pid = 10
            def poll(self):
                return None
            def kill(self) -> None:
                gate.wait()
            def wait(self, timeout=None) -> int:
                raise subprocess.TimeoutExpired("pwsh", timeout)
        other = Live()
        t = time.monotonic()
        problems = stop_children([Stuck(), other], 0.3)
        gate.set()
        self.assertLess(time.monotonic() - t, 5.0)
        self.assertTrue(other.killed, "a stuck kill held back the next child's kill")
        self.assertIn("pid 10: kill did not return by the teardown bound", problems)
        # A08: a look returns false at 59.95 s (hang wait) and at 239.95 s (stall watch): the nap asked for is at most what is left
        for bound, call in ((60.0, "hang"), (240.0, "stall")):
            now, asks = [0.0], []
            def look(bound=bound, now=now) -> int:
                now[0] = bound - 0.05
                return 0
            def nap(sec: float, now=now, asks=asks) -> None:
                asks.append(sec)
                now[0] += 3.0
            if call == "hang":
                self.hang_wait(look, lambda now=now: now[0], nap, t0=0.0, run=self.fake_run(now))
            else:
                self.stall_watch(look, lambda now=now: now[0], nap, lambda: True, bound, 0.0, 0, run=self.fake_run(now))
            self.assertTrue(asks and max(asks) <= 0.05 + 1e-9, f"{call}: a nap of {asks} was asked with 0.05 s left")
        # A11: the finding's malformed results fail with a message, never pass, never a bare TypeError
        rows = [{"k": float(k), "held": "false", "attempts": False, "state": "QUEUED", "granted": 0, "note": "", "position": 2.0, "line": "run-A,run-B"} for k in range(1, 11)]
        u = {"held": {str(k): "OK" for k in range(1, 11)}, "other": None, "error": ""}
        with self.assertRaises(AssertionError):
            self.check_race_results({"rows": rows, "tries": 10}, u)
        with self.assertRaises(AssertionError):
            self.check_race_results({"rows": None}, u)
        good = [{"k": k, "held": True, "attempts": 0, "state": "QUEUED", "granted": False, "note": "", "position": 2, "line": "run-A,run-B"} for k in range(1, 11)]
        self.check_race_results({"rows": good, "tries": 10}, dict(u, other=0))
        # A14: a path with an apostrophe (and a typographic quote) survives as ONE PowerShell literal
        import base64
        path = "C:\\Users\\O'Brien\\Temp\\it\u2019s\\x.psm1"
        b64 = base64.b64encode(path.encode("utf-8")).decode("ascii")   # compared inside PowerShell: no console code page touches the text
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
                            f"if (({self.psq(path)}) -ceq [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('{b64}'))) {{ 'SAME' }} else {{ 'DIFFERENT' }}"],
                           capture_output=True, text=True, timeout=60)
        self.assertEqual((r.returncode, r.stdout.strip()), (0, "SAME"), r.stderr)
        line = base64.b64encode(self.import_line(Path(path), "0" * 64).encode("utf-8")).decode("ascii")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
                            f"$e = $null; $t = $null; [void][System.Management.Automation.Language.Parser]::ParseInput([Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('{line}')), [ref]$t, [ref]$e); @($e).Count"],
                           capture_output=True, text=True, timeout=60)
        self.assertEqual(r.stdout.strip(), "0", f"the import line does not parse with a quote in its path:\n{r.stderr}")

    def test_every_deadline_of_the_race_harness_holds_on_both_sides_of_its_bound(self) -> None:
        # TIMING-BOUND-SWEEP (r7, adversary e5e14112 A05-A09): fake clocks, no real sleep. (1) run_by: a call that ends at deadline + d, d from -2 s to +2 s in 0.05 s steps,
        # with a value and with an exception: accepted iff it ended before the deadline. (2) launch_by: logs ready at r, Popen returns at r + p (r 0..60 by 2.5, p in 0, 0.05,
        # 1, 3, 30 s): the child is returned iff it is back before 60 s, and it is owned whenever Popen returned. (3) stop_children: the slowest kill k (0..90 s) x the child's exit
        # e (0..90 s, never = alive): the teardown always ends by entry + 30 s, every child is detached, and a child is reported iff it was not seen ended by then.
        bad, n = [], 0
        deadline = 60.0
        for i in range(-40, 41):
            d = i * 0.05
            for raises in (False, True):
                now = [deadline - 3.0]
                def call(d=d, raises=raises, now=now):
                    now[0] = deadline + d
                    if raises:
                        raise OSError("io")
                    return "v"
                try:
                    v = self.run_by(call, lambda now=now: now[0], deadline, join=lambda t, _s: t.join())
                    outcome = "value"
                except TimeoutError:
                    outcome = "timeout"
                except OSError:
                    outcome = "error"
                want = ("error" if raises else "value") if d < 0 else "timeout"
                n += 1
                if outcome != want:
                    bad.append(("run_by", d, raises, outcome))
        for ri in range(25):
            ready = ri * 2.5
            for cost in (0.0, 0.05, 1.0, 3.0, 30.0):
                now, owned = [0.0], []
                def open_logs(ready=ready, now=now) -> tuple:
                    now[0] = ready
                    return ()
                def popen(*_l, ready=ready, cost=cost, now=now):
                    now[0] = ready + cost
                    return "child"
                try:
                    got = self.launch_by(lambda now=now: now[0], deadline, open_logs, popen, owned.append,
                                         run=lambda fn, clock, dl: self.run_by(fn, clock, dl, join=lambda t, _s: t.join()))
                except TimeoutError:
                    got = None
                n += 1
                in_time = ready < deadline and ready + cost < deadline
                if (got == "child") != in_time:
                    bad.append(("launch_by returned", ready, cost, got))
                if ready < deadline and owned != ["child"]:
                    bad.append(("launch_by lost a started child", ready, cost, owned))
                if ready >= deadline and owned:
                    bad.append(("launch_by started a child past the deadline", ready, cost))
        for kill in (0.0, 10.0, 29.9, 30.0, 30.1, 45.0, 90.0):
            for exit_at in (0.0, 15.0, 29.9, 30.0, 45.0, None):
                now = [100.0]
                class Kid:
                    pid = 1
                    def wait(self, timeout=None, now=now, exit_at=exit_at) -> int:
                        end = now[0] + timeout
                        if exit_at is not None and 100.0 + exit_at < end:
                            now[0] = max(now[0], 100.0 + exit_at)
                            return 0
                        now[0] = end
                        raise subprocess.TimeoutExpired("pwsh", timeout)
                def kill_all(todo, clock, dl, kill=kill, now=now) -> dict:   # the kills run at once; one that is not back by the deadline is given up AT it
                    end = now[0] + kill
                    now[0] = min(end, dl)
                    return {} if end < dl else {p.pid: "kill did not return by the teardown bound" for p in todo}
                kids = [Kid()]
                problems = stop_children(kids, 30.0, lambda now=now: now[0], kill_all=kill_all)
                n += 1
                still = [p for p in problems if "still running" in p]
                seen_ended = exit_at is not None and exit_at < 30.0
                if now[0] > 130.0 + 1e-9 or kids or bool(still) == seen_ended:
                    bad.append(("stop_children", kill, exit_at, now[0], problems))
        self.assertEqual(n, 81 * 2 + 25 * 5 + 7 * 6)
        self.assertEqual(bad, [], f"a harness deadline is wrong at {len(bad)} of {n} points: {bad}")

    RACE_ROW_TYPES = {"k": int, "held": bool, "attempts": int, "state": str, "granted": bool, "note": str, "position": int, "line": str}

    def check_race_results(self, r, u) -> None:
        """Adversary e5e14112 A11: held="false", attempts=false, k=1.0 and granted=0 passed the race's assertions (a non-empty string is truthy, and Python equates 1.0 with 1
        and False with 0), and {"rows": null} raised a bare TypeError. Each field must be EXACTLY its type (an int is never a bool or a float), or the test fails naming it."""
        def exact(v, t) -> bool:
            return type(v) is t   # bool is a subclass of int, and 1.0 == 1: only the exact type passes
        bad = []
        if not isinstance(r, dict) or set(r) != {"rows", "tries"} or not exact(r.get("tries"), int) or not isinstance(r.get("rows"), list):
            self.fail(f"the waiter's result is not {{rows: [...], tries: <int>}}: {r!r}")
        for i, row in enumerate(r["rows"]):
            if not isinstance(row, dict) or set(row) != set(self.RACE_ROW_TYPES):
                bad.append((i, "keys", row))
                continue
            bad.extend((i, key, row[key]) for key, t in self.RACE_ROW_TYPES.items() if not exact(row[key], t))
        if not exact(u.get("other"), int) or not exact(u.get("error"), str) or not all(exact(k, str) and exact(v, str) for k, v in u["held"].items()):
            bad.append(("updater", u))
        self.assertEqual(bad, [], f"the race's results carry fields of the wrong type: {bad}")

    def test_an_older_ready_ticket_being_heartbeat_rewritten_is_never_overtaken_by_a_younger_waiter(self) -> None:
        # Grok CoS G4 (#878, 678e5fad): Update-VenueTicket rewrote the ticket IN PLACE (open ReadWrite + FileShare.Read, SetLength(0), Write), so a younger waiter that read the older
        # READY ticket inside that window got BUSY or a truncated body, took it for not ready, made itself head and took the claim. The REAL writer runs in one process while
        # a younger waiter requests the claim in another, over and over: the younger one must never be granted while the older ready ticket stands in the line.
        # CI-FLAKE-VENUE-CLAIM-FIFO-REQUEST-COUNT-1 r2: the race is DRIVEN by a counted hold, not hoped for. The old precondition counted the requests that fit in a 10 s wall window and a
        # loaded hosted runner fit 5 (merge_group run 49045715112, "5 not greater than 10"); markers written around the two opaque calls could not prove the calls overlapped either.
        # A COPY of the module (never the shipped one; the TIMING-1 seam style of this file) carries two holds, one per process, met by files in sig\:
        #   * the waiter's Request-VenueClaim, right after its own ticket's flip to waiting and BEFORE the line is read, writes w<k>.at and waits for u<k>.mid;
        #   * the updater's Write-VenueTicketAtomic, with the older ticket's new body written and NOT yet published (before the rename), sees w<k>.at, writes u<k>.mid and waits for
        #     w<k>.done, which the waiter writes only after Request-VenueClaim has RETURNED; right after that attempt's OWN rename it writes u<k>.pub, and the waiter starts its next
        #     round only once u<k>.pub exists (so the rewrite that was held is the one that landed, and no read of the waiter's overlaps that rename).
        # So in each of the N rounds the waiter's WHOLE head decision (the line read, the settle re-read, the claim attempt, the after-grant census) runs while one rewrite of the older
        # READY ticket is in flight, whatever the host load, and that rewrite lands afterwards (asserted OK per round). With the in-place writer of 678e5fad the same hold sits between
        # SetLength(0) and the Write: the older ticket reads busy for the whole decision and the younger waiter takes the claim (RED). Nothing is counted by a clock: a hold not met in
        # 60 s FAILS the test, so a race that did not happen still fails. Each held decision must also have SEEN the older ticket ahead (queue run-A,run-B, position 2) and made NO claim
        # attempt at all (a counted seam at the top of Invoke-VenueClaimAttempt: a take that is given back after a later census is still an overtake attempt; adversary d4e4e272 A3).
        # r3: the held rounds cannot stop INSIDE the rename itself, so the publish step is pinned STRUCTURALLY instead (below): the old free phase of unheld requests counted requests
        # and rewrites outside the opaque calls, which proves no overlap (adversary d4e4e272 A1, A2), so it is gone.
        rounds = 10
        import hashlib
        src = MODULE.read_text(encoding="utf-8")   # adversary c6d64879 A4: read ONCE; the pin checks these bytes and the children run a copy made from them (hash-checked at import)
        self.pin_ticket_writers(src)
        closure = self.pin_race_closure(src)   # adversary e5e14112 A01-A04: the race runs only the code it was reviewed for
        resolve = self.resolve_check(closure)   # run by each child right after its import
        sig, ready, done = self.case / "sig", self.case / "updater-ready.txt", self.case / "updater-done.txt"
        stop, updater_log = self.case / "waiter-stop.txt", self.case / "updater-out.txt"
        sig.mkdir()
        # Every 60 s bound below is a HANG bound per step, never a count: its clock starts BEFORE the signal it waits on is written (adversary 50bcab4e A4) and is read AFTER the file
        # was looked for (218312f3 A1); the scenario as a whole has no wall cap (7fb8af94 A1, 50bcab4e A3: a slow host is slow, not wrong). Both loops are swept with fake clocks in
        # test_every_race_hang_bound_fails_a_signal_first_seen_at_or_past_60_s_whatever_the_probe_and_nap_cost.
        wait = self.HANG_WAIT
        hold = (
            self.RACE_LOOK_TYPE +   # adversary e5e14112 A08: every hold's look is bounded by what is left of its 60 s
            "function Wait-FifoRaceHold([string]$Side) {\n"
            f"    $sig = {self.psq(sig)}\n"
            "    if ($Side -ceq 'attempt') { if ([string]$global:FifoRaceRole -ceq 'waiter') { $global:FifoRaceAttempts++ }; return }   # every claim attempt the waiter makes, whatever it then does with the claim\n"
            "    if ($Side -ceq 'waiter') {\n"
            "        if ([string]$global:FifoRaceRole -cne 'waiter') { return }\n"
            "        $k = [int]$global:FifoRaceRound\n"
            "        $sw = [Diagnostics.Stopwatch]::StartNew()\n"
            "        [IO.File]::WriteAllText((Join-Path $sig \"w$k.at\"), '')\n"
            "        " + wait.format(path='(Join-Path $sig "u$k.mid")', late='throw "FIFO_RACE_HOLD round ${k}: no rewrite of the older ticket was held in flight within 60 s (u$k.mid)"') + "\n"
            "        $global:FifoRaceHeld = $k\n"
            "        return\n"
            "    }\n"
            "    if ([string]$global:FifoRaceRole -cne 'updater') { return }\n"
            "    if ($Side -ceq 'published') {   # right after the rename: the publish of the HELD attempt itself, never a later retry (adversary 218312f3 A2)\n"
            "        if ([int]$global:FifoRacePending -gt 0) { [IO.File]::WriteAllText((Join-Path $sig \"u$($global:FifoRacePending).pub\"), ''); $global:FifoRacePending = 0 }\n"
            "        return\n"
            "    }\n"
            "    if ([string]$global:FifoRaceError -cne '') { throw \"FIFO_RACE_ERROR $($global:FifoRaceError)\" }   # adversary e5e14112 A10: once a hold went late, no attempt of this update (a retry included) reaches its rename\n"
            "    $global:FifoRacePending = 0   # every attempt that reaches its rename clears it: a held attempt whose rename then failed is never published by a retry\n"
            "    if ($global:FifoRaceHeld.Count -gt 0) { $global:FifoRaceRetried = $true }   # adversary 50bcab4e A5: another attempt of the SAME update reached a rename after the held one\n"
            "    $k = [int]$global:FifoRaceNext\n"
            "    $at = [FifoRaceLook]::Exists((Join-Path $sig \"w$k.at\"), 60000.0)   # adversary e5e14112 A08 (sibling): this look is bounded too\n"
            "    if ($at -lt 0) { $global:FifoRaceError = \"round ${k}: the look for w$k.at did not return within 60 s\"; throw \"FIFO_RACE_ERROR $($global:FifoRaceError)\" }\n"
            "    if ($at -eq 0) { return }\n"
            "    $global:FifoRaceNext = $k + 1\n"
            "    $global:FifoRaceHeld.Add($k)\n"
            "    $sw = [Diagnostics.Stopwatch]::StartNew()\n"
            "    [IO.File]::WriteAllText((Join-Path $sig \"u$k.mid\"), '')\n"
            "    " + wait.format(path='(Join-Path $sig "w$k.done")', late="$global:FifoRaceError = \"round ${k}: the waiter's request did not return within 60 s (w$k.done)\"; throw \"FIFO_RACE_ERROR $($global:FifoRaceError)\"") + "\n"   # A10: the late hold never returns into the rename
            "    $global:FifoRacePending = $k\n"
            "}\n\n")
        text = src   # the bytes the pin checked (adversary c6d64879 A4: never a second read of the module, which could be other bytes)
        seams = (("function Write-VenueTicketAtomic {\n", hold, ""), ("        [IO.File]::Move($tmp, $Path, $true)", "        Wait-FifoRaceHold 'updater'\n", "        Wait-FifoRaceHold 'published'\n"),
                 ("    $removed = [System.Collections.Generic.List[object]]::new()\n    Remove-VenueOrphanTicketTemps -Venue $Venue -ClaimDir $ClaimDir", "    Wait-FifoRaceHold 'waiter'\n", ""),
                 ("        [string]$ClaimDir = '', [int]$OwnerPid = $PID)\n    $path = Get-VenueClaimPath -Venue $Venue -ClaimDir $ClaimDir\n", "", "    Wait-FifoRaceHold 'attempt'\n"))
        for anchor, before, after in seams:   # `after` goes after the anchor's whole line
            self.assertEqual(text.count(anchor), 1, f"seam anchor moved in {MODULE}: {anchor!r}")
            i = text.index(anchor)
            j = text.index("\n", i + len(anchor) - 1) + 1
            text = text[:i] + before + text[i:j] + after + text[j:]
        copy = copy_with_siblings(MODULE, self.case / "held" / "dv", text, source_text=src)   # adversary 973451be A4: the original module is never opened again
        data = copy.read_bytes()   # adversary 973451be A5: ONE read of the copy: the bytes compared are the bytes hashed, and both children import only these bytes
        self.assertEqual(data.decode("utf-8").replace("\r\n", "\n"), text, "the copy the children import is not the checked source with its seams")
        copy_sha = hashlib.sha256(data).hexdigest()
        updater = self.case / "updater.ps1"
        updater.write_text(   # the updater process OWNS the older ticket (a ticket whose owner pid is dead is reaped as stale), so it runs until the waiter's stop file (tearDown kills it otherwise)
            "$ErrorActionPreference = 'Stop'\n"
            + self.import_line(copy, copy_sha) + resolve +
            "$global:FifoRaceRole = 'updater'; $global:FifoRaceNext = 1; $global:FifoRaceError = ''; $global:FifoRaceHeld = [System.Collections.Generic.List[int]]::new()\n"
            f"$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir {self.psq(self.claims)} -StaleAfterSec 600\n"
            f"[IO.File]::WriteAllText({self.psq(ready)}, '1')\n"
            "$held = [ordered]@{}; $other = 0\n"
            f"while (-not (Test-Path -LiteralPath {self.psq(stop)}) -and $global:FifoRaceError -ceq '') {{\n"
            "  $global:FifoRaceHeld.Clear(); $global:FifoRaceRetried = $false\n"
            "  $res = [string](Update-VenueTicket -Ticket $A -Phase 'waiting')\n"
            "  foreach ($k in $global:FifoRaceHeld) { $held[[string]$k] = $(if ($global:FifoRaceRetried) { \"RETRIED-$res\" } else { $res }) }   # the rewrite held in flight across round k, and how THAT attempt ended\n"
            "  if ($global:FifoRaceHeld.Count -eq 0 -and $res -cne 'OK') { $other++ }\n"
            "}\n"
            f"[IO.File]::WriteAllText({self.psq(done)}, ([pscustomobject]@{{ held = $held; other = $other; error = $global:FifoRaceError }} | ConvertTo-Json -Compress))\n", encoding="utf-8")
        t0 = time.monotonic()   # adversary a5b270cc A5: the startup clock starts BEFORE the updater (the writer of the ready signal) is started, so a ready written at 61 s fails
        try:   # adversary 8b242be4 A6: an updater that dies is reported with its own error, never as a bare missing file; c7c28256 A6/A7: the log open and the launch run by the 60 s
            p = self.launch_by(time.monotonic, t0 + self.HANG_BOUND, lambda: (open(updater_log, "w", encoding="utf-8"),),
                               lambda out: subprocess.Popen([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(updater)], stdout=out, stderr=subprocess.STDOUT), self.own)
        except (TimeoutError, OSError) as exc:   # adversary e5e14112 A05/A06: a late launch or a failed log close; a child that did start is already owned (tearDown stops it)
            self.fail(f"the updater process was not started within {self.HANG_BOUND} s ({exc!r})")
        # adversary d4e4e272 A1 (sibling): a start seen only past 60 s fails; 973451be A2 / c7c28256 A4 (sibling): each look is given only what is left of the 60 s
        seen, late = self.hang_wait(ready.exists, time.monotonic, time.sleep, lambda: p.poll() is None, t0=t0, run=self.run_by)
        if not (seen and not late):   # adversary a5b270cc A7: the log is read only on the failure path, and an unreadable log never replaces the failure
            self.fail(f"the updater process did not start within 60 s (seen={seen}):\n{self.read_log(updater_log)}")
        pub_wait = wait.format(path=f"(Join-Path {self.psq(sig)} ('u' + $k + '.pub'))", late='throw "FIFO_RACE_HOLD round ${k}: the held rewrite of the older ticket was not itself published within 60 s (u$k.pub)"')
        try:   # adversary c6d64879 A3: the waiter runs while it makes progress (a new file in sig\: its own try marker, or a hold's signal); STALL_BOUND without one fails the test
            r = self.ps_watched(resolve + f"""
$global:FifoRaceRole = 'waiter'
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$rows = [System.Collections.Generic.List[object]]::new(); $tries = 0
function Get-Line($r) {{ @($r.queue | ForEach-Object {{ if ($null -ne $_.ticket) {{ [string]$_.ticket.runDir }} else {{ '?' + [string]$_.state }} }}) -join ',' }}
for ($k = 1; $k -le {rounds}; $k++) {{
  while ($true) {{
    $tries++
    [IO.File]::WriteAllText((Join-Path {self.psq(sig)} ('t' + $tries + '.try')), '')   # progress for the parent's stall watch
    if ($tries -gt {4 * rounds}) {{ throw "FIFO_RACE_HOLD round $k was never reached: $tries requests returned before the hold (TICKET_PHASE_BUSY)" }}
    $global:FifoRaceRound = $k; $global:FifoRaceHeld = 0; $global:FifoRaceAttempts = 0
    $r = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B
    $held = ($global:FifoRaceHeld -eq $k); $attempts = [int]$global:FifoRaceAttempts
    if ($r.granted) {{ [void](Release-VenueClaim -Venue bachelor -Nonce $r.claim.nonce -ClaimDir $d) }}
    if ($held) {{
      $sw = [Diagnostics.Stopwatch]::StartNew()
      [IO.File]::WriteAllText((Join-Path {self.psq(sig)} ('w' + $k + '.done')), '')   # only now may the older ticket's held rewrite land: the whole request ran inside it
      {pub_wait}
    }}
    $rows.Add([pscustomobject]@{{ k = $k; held = $held; attempts = $attempts; state = [string]$r.state; granted = [bool]$r.granted; note = [string]$r.note; position = [int]$r.position; line = (Get-Line $r) }})
    if ($held) {{ break }}
  }}
}}
[pscustomobject]@{{ rows = @($rows); tries = $tries }} | ConvertTo-Json -Compress -Depth 4
""", module=copy, sha256=copy_sha, progress=lambda: len(list(sig.iterdir())))
        except AssertionError as e:   # adversary 50bcab4e A8: a waiter that failed because the updater died is reported with the updater's own output
            raise AssertionError(f"{e}\nupdater output:\n{self.read_log(updater_log)}") from None
        # the updater ends at the stop file once its current heartbeat returns (no hold is armed past the last round): a hang bound of the swept shape, never a bare wait. The PARENT
        # writes the stop file and starts the clock right before it (adversary 973451be A3: the waiter wrote it and the clock started only when the parent saw the waiter end).
        t_stop = time.monotonic()
        try:   # adversary c7c28256 A7: the stop file's write runs by the same 60 s deadline (a share that stops answering the create is a failure at the deadline, never a hang)
            self.run_by(lambda: stop.write_text("1", encoding="utf-8"), time.monotonic, t_stop + self.HANG_BOUND)
            ended, late = self.hang_wait(lambda: p.poll() is not None, time.monotonic, time.sleep, t0=t_stop, run=self.run_by)   # adversary e5e14112 A08 (sibling)
        except TimeoutError:
            ended, late = False, True
        if late or not ended:
            problems = stop_children(self._children)   # adversary c7c28256 A8 (sibling)
            self.fail(f"the updater did not end within {self.HANG_BOUND} s of the waiter's stop file{' teardown: ' + str(problems) if problems else ''}:\n{self.read_log(updater_log)}")
        try:   # adversary c6d64879 A7: an updater that failed is reported with its exit code and its own output, never as a bare JSONDecodeError
            if p.returncode != 0:
                raise ValueError(f"exit code {p.returncode}")
            u = json.loads(self.run_by(lambda: done.read_text(encoding="utf-8"), time.monotonic, time.monotonic() + self.HANG_BOUND))
            if not isinstance(u, dict) or set(u) != {"held", "other", "error"} or not isinstance(u["held"], dict):   # adversary c7c28256 A9: a wrong root keeps the diagnostics
                raise ValueError(f"not the updater's result object: {u!r}")
        except (OSError, ValueError, TimeoutError) as exc:   # json.JSONDecodeError is a ValueError
            self.fail(f"the updater ended without its result ({exc}):\n{self.read_log(updater_log)}")
        self.check_race_results(r, u)   # adversary e5e14112 A11: every field of both results has its exact type before any assertion reads it
        self.assertEqual(u["error"], "", f"the race was not exercised: {u}")
        held = [row for row in r["rows"] if row["held"]]
        self.assertEqual([row["k"] for row in held], list(range(1, rounds + 1)), f"the race was not exercised: not every round's request ran inside a held rewrite ({r})")
        self.assertEqual(u["held"], {str(k): "OK" for k in range(1, rounds + 1)}, f"each held rewrite of the older ticket must itself land after the waiter's round ({u})")
        wins = [row for row in r["rows"] if row["granted"]]
        self.assertEqual(wins, [], f"the younger waiter took the claim in {len(wins)} of {r['tries']} requests while the older READY ticket was being rewritten: {wins}")
        # adversary d4e4e272 A3: "not the head, so no attempt" is OBSERVED, not inferred from the answer: a waiter that tried for the claim (and gave it back after a later census) fails here
        tried = [row for row in r["rows"] if row["attempts"] != 0]
        self.assertEqual(tried, [], f"the younger waiter tried for the claim while the older READY ticket stood ahead of it: {tried}")
        # adversary 50bcab4e A1: each held decision SAW the older ticket ahead of it (the census, not just the answer): queued second, behind run-A
        self.assertEqual([(row["state"], row["note"], row["position"], row["line"]) for row in held], [("QUEUED", "", 2, "run-A,run-B")] * rounds,
                         f"every held round reaches the head decision and is queued behind the older ticket ({r})")

    FLIP_BUSY = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Phase @@PHASE@@ -StaleAfterSec 600
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
[IO.File]::WriteAllText('@@READY@@', $A.path)
$t0 = [DateTime]::UtcNow
while (-not (Test-Path -LiteralPath '@@HELD@@') -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 30) { Start-Sleep -Milliseconds 50 }
$sw = [Diagnostics.Stopwatch]::StartNew()
$r = Request-VenueClaim -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Ticket $A
$elapsed = $sw.Elapsed.TotalSeconds
$phase = (Get-Content -LiteralPath $A.path -Raw | ConvertFrom-Json).phase
[pscustomobject]@{ state = $r.state; granted = [bool]$r.granted; phase = $phase; note = [string]$r.note; ticket = $A.name; elapsed = $elapsed } | ConvertTo-Json -Compress
"""

    def run_flip_with_a_foreign_handle(self, release_after_sec: float | None, phase: str = "cooldown", template: str | None = None, module: Path | None = None) -> dict:
        # a handle opened WITHOUT FileShare.Delete (CPython's open() on Windows shares read and write, not delete) on the older waiter's ticket makes the heartbeat's rename-over fail
        import threading
        ready, held = self.case / "flip-ready.txt", self.case / "flip-held.txt"
        for f in (ready, held):   # a second call in one test (subtests) must not see the first call's hand-off files
            f.unlink(missing_ok=True)
        stop = threading.Event()
        def holder() -> None:
            t0 = time.time()
            while not ready.exists() and time.time() - t0 < 60:
                time.sleep(0.02)
            path = ready.read_text(encoding="utf-8").strip()
            fh = open(path, "rb")
            try:
                held.write_text("1", encoding="utf-8")
                if release_after_sec is None:
                    stop.wait(60)
                else:
                    time.sleep(release_after_sec)
            finally:
                fh.close()
        th = threading.Thread(target=holder, daemon=True)
        th.start()
        try:
            return self.ps((template or self.FLIP_BUSY).replace("@@READY@@", str(ready)).replace("@@HELD@@", str(held)).replace("@@PHASE@@", phase), module)
        finally:
            stop.set()
            th.join(timeout=70)

    def test_a_waiter_whose_phase_flip_stays_busy_is_queued_and_never_goes_on_as_if_it_landed(self) -> None:
        # Grok CoS G7 (#878, 75d63036): Request-VenueClaim acted only on LOST from the cooldown -> waiting flip. On BUSY it went on to the head check while its ticket still read cooldown, so
        # every other waiter's ready check skipped it, and it took the claim on a ticket the line saw as not ready. On a flip that stays BUSY it must return QUEUED (not granted), with a typed note.
        r = self.run_flip_with_a_foreign_handle(None)
        self.assertEqual((r["state"], r["granted"]), ("QUEUED", False), f"the flip did not land but the request went on: {r}")
        self.assertEqual(r["phase"], "cooldown", "the ticket was never rewritten while the foreign handle held it")
        self.assertIn("TICKET_PHASE_BUSY", r["note"], "the typed line is missing")
        self.assertIn(r["ticket"], r["note"], "the typed line does not name the ticket")
        self.assertIn("waiting", r["note"], "the typed line does not name the phase")

    def test_a_phase_flip_that_is_busy_for_a_moment_is_retried_and_lands(self) -> None:
        # G7: a BUSY that clears within the short bound (about 2 s) is retried, not given up on: the flip lands and the request goes on as a ready waiter.
        r = self.run_flip_with_a_foreign_handle(0.9)
        self.assertEqual(r["phase"], "waiting", f"a transient BUSY was not retried until the flip landed: {r}")
        self.assertEqual((r["state"], r["granted"]), ("TAKEN", True), r)
        self.assertEqual(r["note"], "")

    ORPHAN_TMP = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d
$dir = Split-Path -Parent $A.path
$old = Join-Path $dir ($A.name + '.' + ('a' * 32) + '.tmp')
$new = Join-Path $dir ($A.name + '.' + ('b' * 32) + '.tmp')
$odd = Join-Path $dir 'notes.tmp'
foreach ($p in @($old, $new, $odd)) { [IO.File]::WriteAllText($p, 'x') }
(Get-Item -LiteralPath $old).LastWriteTimeUtc = [DateTime]::UtcNow.AddMinutes(-10)
(Get-Item -LiteralPath $odd).LastWriteTimeUtc = [DateTime]::UtcNow.AddMinutes(-10)
$r = Request-VenueClaim -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Ticket $A
[pscustomobject]@{ oldGone = -not (Test-Path -LiteralPath $old); newKept = (Test-Path -LiteralPath $new); oddKept = (Test-Path -LiteralPath $odd); ticketKept = (Test-Path -LiteralPath $A.path); state = $r.state } | ConvertTo-Json -Compress
"""

    def test_an_orphaned_ticket_temp_file_older_than_five_minutes_is_reaped_and_a_fresh_one_is_kept(self) -> None:
        # Grok CoS G8 (#878): Write-VenueTicketAtomic leaves <ticket>.<guid>.tmp behind when the process dies between CreateNew and the rename. The stale sweep reaps those older than 5 minutes.
        r = self.ps(self.ORPHAN_TMP)
        self.assertTrue(r["oldGone"], "an orphaned ticket temp file older than 5 minutes was not reaped")
        self.assertTrue(r["newKept"], "a fresh temp file (a heartbeat in flight) was removed")
        self.assertTrue(r["oddKept"], "a file that is not a ticket temp name was removed")
        self.assertTrue(r["ticketKept"])

    # ---- r7: the adversary pass on fb635c0b (A1 A2 A3 A4 A5 A6 A7 A8 A9 A10 A13) ----

    def seam_module(self, anchor: str, replacement: str) -> Path:
        text = MODULE.read_text(encoding="utf-8")
        self.assertEqual(text.count(anchor), 1, f"seam anchor moved: {anchor!r}")
        return copy_with_siblings(MODULE, Path(tempfile.mkdtemp(prefix="seam-", dir=self.case)), text.replace(anchor, replacement))

    SEAM_A1 = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Phase cooldown -StaleAfterSec 600
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$job = Start-Job -ArgumentList $B, $d, '@@SEAMMOD@@', '@@MARK@@' -ScriptBlock { param($B, $d, $m, $mark) $env:SEAM_MARK = $mark; Import-Module $m -Force -DisableNameChecking; Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B }
$t0 = [DateTime]::UtcNow
while (-not (Test-Path -LiteralPath '@@MARK@@') -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 60) { Start-Sleep -Milliseconds 50 }
$flip = Update-VenueTicket -Ticket $A -Phase 'waiting'
$r = Receive-Job $job -Wait -AutoRemoveJob
[pscustomobject]@{ flip = $flip; state = [string]$r.state; granted = [bool]$r.granted; claimExists = (Test-Path -LiteralPath (Join-Path $d 'bachelor.claim.json')) } | ConvertTo-Json -Compress
"""

    def test_a_waiter_that_picked_itself_head_gives_the_claim_back_when_an_older_ticket_became_ready_meanwhile(self) -> None:
        # r7 adversary A1 (blocker): B chose itself head from a snapshot in which the older A was still in cooldown, A's flip to waiting landed, and B then took the claim from that old
        # snapshot. B is paused between its head check and its claim attempt (a seam in a module copy); A's flip lands meanwhile; B must not keep a claim an older ready ticket is owed.
        mark = self.case / "seam-a1-mark.txt"
        mod = self.seam_module("    $r = Invoke-VenueClaimAttempt @attemptArgs\n", "    [IO.File]::WriteAllText($env:SEAM_MARK, '1'); Start-Sleep -Milliseconds 2500\n    $r = Invoke-VenueClaimAttempt @attemptArgs\n")
        r = self.ps(self.SEAM_A1.replace("@@SEAMMOD@@", str(mod)).replace("@@MARK@@", str(mark)))
        self.assertEqual(r["flip"], "OK")
        self.assertEqual((r["state"], r["granted"]), ("QUEUED", False), f"the younger waiter kept the claim although the older ticket became ready before it was taken: {r}")
        self.assertFalse(r["claimExists"], "the claim was not given back")

    SEAM_A2 = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -StaleAfterSec 600
$job = Start-Job -ArgumentList $A, '@@SEAMMOD@@', '@@MARK@@' -ScriptBlock { param($A, $m, $mark) $env:SEAM_MARK = $mark; Import-Module $m -Force -DisableNameChecking; Update-VenueTicket -Ticket $A -Phase 'waiting' }
$t0 = [DateTime]::UtcNow
while (-not (Test-Path -LiteralPath '@@MARK@@') -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 60) { Start-Sleep -Milliseconds 50 }
$removed = Remove-VenueTicket -Ticket $A
$beat = Receive-Job $job -Wait -AutoRemoveJob
[pscustomobject]@{ removed = [string]$removed; beat = [string]$beat; exists = (Test-Path -LiteralPath $A.path) } | ConvertTo-Json -Compress
"""

    def test_a_heartbeat_in_flight_cannot_bring_back_a_ticket_that_was_just_removed(self) -> None:
        # r7 adversary A2: the heartbeat read the nonce and closed its handle; its rename-over then RE-CREATED a ticket a reaper or its owner had removed in between (File.Move with overwrite
        # publishes to an absent name), so a reaped or ended ticket came back. The heartbeat now holds its read handle (share Read + Delete) across the check and the rename: a remove cannot open the file.
        mark = self.case / "seam-a2-mark.txt"
        anchor = "try { Write-VenueTicketAtomic -Path $Ticket.path "   # a prefix: the call's later arguments (the budget) may change
        mod = self.seam_module(anchor, "[IO.File]::WriteAllText($env:SEAM_MARK, '1'); Start-Sleep -Milliseconds 2500; " + anchor)
        r = self.ps(self.SEAM_A2.replace("@@SEAMMOD@@", str(mod)).replace("@@MARK@@", str(mark)))
        self.assertNotEqual(r["removed"], "REMOVED", f"the ticket was removed while its heartbeat sat between the nonce check and the rename, and the heartbeat then brought it back: {r}")
        self.assertEqual((r["beat"], r["exists"]), ("OK", True))

    SEAM_A3 = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -OwnerPid @@S@@
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$job = Start-Job -ArgumentList $A.path, '@@MARK@@' -ScriptBlock { param($p, $mark) $fs = [IO.File]::Open($p, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None); [IO.File]::WriteAllText($mark, '1'); Start-Sleep -Milliseconds 800; $fs.Dispose() }
$t0 = [DateTime]::UtcNow
while (-not (Test-Path -LiteralPath '@@MARK@@') -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 60) { Start-Sleep -Milliseconds 20 }
$r = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B
Receive-Job $job -Wait -AutoRemoveJob | Out-Null
[pscustomobject]@{ state = [string]$r.state; granted = [bool]$r.granted } | ConvertTo-Json -Compress
"""

    def test_an_older_ready_ticket_that_is_unreadable_for_a_moment_is_read_again_before_a_younger_waiter_may_pass_it(self) -> None:
        # r7 adversary A3: an older READY ticket whose file was busy for a moment (no parsed phase) was skipped by the head filter and the younger waiter took the free claim. A busy older ticket is
        # read again for a short bound first; one still unreadable after it stays "phase unknown, not ready" (test_a_ticket_being_rewritten_whose_phase_cannot_be_read pins that: a ticket held for good must not block the line).
        mark = self.case / "seam-a3-mark.txt"
        r = self.ps(self.SEAM_A3.replace("@@S@@", str(self.sleeper().pid)).replace("@@MARK@@", str(mark)))   # A belongs to another process: a ticket of this process never blocks its owner (r8 rule 1)
        self.assertEqual((r["state"], r["granted"]), ("QUEUED", False), f"the younger waiter passed an older ready ticket that was only briefly unreadable: {r}")

    def test_an_already_ready_waiter_whose_heartbeat_rename_is_refused_still_tries_the_claim(self) -> None:
        # r7 adversary A4: the G7 guard queued a waiter whose heartbeat could not land even when its ticket ALREADY read waiting (a read-only observer without FileShare.Delete), and the younger
        # waiter queued behind it: both waited on a free claim. Only a flip that left the ticket NOT ready is refused.
        r = self.run_flip_with_a_foreign_handle(None, phase="waiting")
        self.assertEqual((r["state"], r["granted"]), ("TAKEN", True), f"a ready head was kept from a free claim by a refused heartbeat: {r}")

    BUDGET_BUSY = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -StaleAfterSec 600
[IO.File]::WriteAllText('@@READY@@', $A.path)
$t0 = [DateTime]::UtcNow
while (-not (Test-Path -LiteralPath '@@HELD@@') -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 30) { Start-Sleep -Milliseconds 50 }
$global:SeamSteps = [Collections.Generic.List[string]]::new(); $global:SeamRenameHoldMs = @@HOLD@@
$sw = [Diagnostics.Stopwatch]::StartNew()
$r = Update-VenueTicket -Ticket $A -Phase 'waiting' -BudgetSec 0.3
[pscustomobject]@{ result = [string]$r; elapsed = $sw.Elapsed.TotalSeconds; steps = @($global:SeamSteps) } | ConvertTo-Json -Compress
"""
    # CI-FLAKE-VENUE-CLAIM-FIFO-TIMING-1: the update's own budget clock ($clock), read by a seam in a module COPY at each budget ask before an attempt (ASK), after it lets the attempt
    # start (START), and at each back-off (SLEEP: the clock before Get-VenueBackoffMs read it, and the milliseconds it chose). $global:SeamRenameHoldMs holds the FIRST rename that
    # many ms after Write-VenueTicketAtomic's last budget ask (a step already in flight, as a stalled runner holds one).
    BUDGET_SEAMS = (
        ("        if ($attempt -gt 1) { Start-Sleep -Milliseconds (Get-VenueBackoffMs ($attempt - 1) $clock $BudgetSec) }",
         "        if ($attempt -gt 1) { $seamAt = $clock.Elapsed.TotalSeconds; $seamMs = Get-VenueBackoffMs ($attempt - 1) $clock $BudgetSec; "
         "$global:SeamSteps.Add('SLEEP ' + $attempt + ' ' + $seamAt.ToString('R', [Globalization.CultureInfo]::InvariantCulture) + ' ' + $seamMs); Start-Sleep -Milliseconds $seamMs }"),
        ("        if ($BudgetSec -gt 0 -and $clock.Elapsed.TotalSeconds -ge $BudgetSec) { break }\n",
         "        $global:SeamSteps.Add('ASK ' + $attempt + ' ' + $clock.Elapsed.TotalSeconds.ToString('R', [Globalization.CultureInfo]::InvariantCulture))\n"
         "        if ($BudgetSec -gt 0 -and $clock.Elapsed.TotalSeconds -ge $BudgetSec) { break }\n"
         "        $global:SeamSteps.Add('START ' + $attempt)\n"),
        ("        [IO.File]::Move($tmp, $Path, $true)",
         "        if ($global:SeamRenameHoldMs -gt 0) { $global:SeamSteps.Add('HOLD'); Start-Sleep -Milliseconds $global:SeamRenameHoldMs; $global:SeamRenameHoldMs = 0 }\n"
         "        [IO.File]::Move($tmp, $Path, $true)"),
    )

    def test_a_ticket_update_with_a_budget_starts_no_attempt_and_sleeps_no_back_off_past_it(self) -> None:
        # r7 adversary A6: Request-VenueClaim admitted a whole five-attempt update while less than one attempt's budget remained, so a flip could land after its 2 s. Update-VenueTicket
        # now takes -BudgetSec: with the rename refused for good, it answers BUSY inside the budget (plus one attempt), never the full five attempts and their back-offs.
        # CI-FLAKE-VENUE-CLAIM-FIFO-TIMING-1: bounded on the update's OWN clock and on counted attempts, never on the runner's wall time (a hosted runner held one in-flight step and the
        # whole call took 1.02 s, run 46412812828). An ASK read at or past the budget comes before the product's own ask, so no START may follow it; a SLEEP that sleeps at all ends
        # inside the budget. 'held-rename': the first rename is held 1 s in flight, past the 0.3 s budget, so exactly ONE attempt starts and the next back-off sleeps nothing.
        budget = 0.3
        text = MODULE.read_text(encoding="utf-8")
        for anchor, _ in self.BUDGET_SEAMS:
            self.assertEqual(text.count(anchor), 1, f"seam anchor moved: {anchor!r}")
        for anchor, seam in self.BUDGET_SEAMS:
            text = text.replace(anchor, seam)
        mod = copy_with_siblings(MODULE, Path(tempfile.mkdtemp(prefix="seam-budget-", dir=self.case)), text)
        for name, hold_ms in (("free-running", 0), ("held-rename", 1000)):
            with self.subTest(case=name):
                r = self.run_flip_with_a_foreign_handle(None, template=self.BUDGET_BUSY.replace("@@HOLD@@", str(hold_ms)), module=mod)
                self.assertEqual(r["result"], "BUSY", r)
                steps = [s.split() for s in r["steps"]]
                asks = {int(s[1]): float(s[2]) for s in steps if s[0] == "ASK"}
                starts = [int(s[1]) for s in steps if s[0] == "START"]
                sleeps = [(int(s[1]), float(s[2]), int(s[3])) for s in steps if s[0] == "SLEEP"]
                # attempts start in order from 1, at most five. None at all is a correct answer too: a runner held between the ASK sample and the product's own ask (which reads
                # the clock later) leaves ASK 1 under the budget and the product's ask past it (adversary-55bbd069.json A2), so the ASK is never required to read it spent.
                self.assertEqual(starts, list(range(1, len(starts) + 1)), r)
                self.assertLessEqual(len(starts), 5, r)
                for n in starts:
                    self.assertLess(asks[n], budget, f"attempt {n} started although the budget clock read {asks[n]} s before the update's own ask: {r}")
                for n, at, ms in sleeps:
                    if ms > 0:
                        self.assertLessEqual(at + ms / 1000.0, budget + 1e-9, f"the back-off before attempt {n} slept past the budget: {r}")
                if hold_ms:
                    # adversary-e5bf01b9.json A1: a runner held inside attempt 1 BEFORE the rename spends the budget there, and the publish is refused before the held rename is
                    # reached (no HOLD). Either way the budget is spent within attempt 1: at most that one attempt starts, a next ask (when attempt 1 did not end the loop itself, as
                    # its ask after the path check does, adversary-55bbd069.json A1) reads the budget spent (the hold, when it ran), and a back-off before it sleeps nothing.
                    self.assertLessEqual(len(starts), 1, f"an attempt started after the first one had spent the budget: {r}")
                    if 2 in asks:
                        held = ["HOLD"] in steps
                        self.assertGreaterEqual(asks[2], hold_ms / 1000.0 if held else budget, f"the ask after attempt 1 did not see the budget spent: {r}")
                    self.assertLessEqual(len(sleeps), 1, r)
                    self.assertTrue(all(ms == 0 for _, _, ms in sleeps), f"a back-off slept after the budget was spent: {r}")
                else:
                    # an update with no budget sleeps 40+80+120+160 ms: with one, the back-offs fit inside it
                    self.assertLessEqual(sum(ms for _, _, ms in sleeps) / 1000.0, budget, r)

    def test_the_phase_flip_retry_of_a_request_stays_inside_its_two_second_bound(self) -> None:
        # r7 adversary A6 (the request level): a flip that cannot land is still QUEUED, within about 2 s (the unbounded reads after it are not part of the bound).
        r = self.run_flip_with_a_foreign_handle(None)
        self.assertEqual(r["state"], "QUEUED")
        self.assertLess(r["elapsed"], 2.6, f"the retry ran well past its 2 s bound: {r}")

    SEAM_A9 = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d
$files = @(Get-ChildItem -LiteralPath (Split-Path -Parent $A.path) -File | ForEach-Object { $_.Name })
$rows = @(Get-VenueTickets -Venue bachelor -ClaimDir $d)
[pscustomobject]@{ files = $files.Count; rows = $rows.Count; returned = $A.name; names = ($rows | ForEach-Object { $_.name }) -join ',' } | ConvertTo-Json -Compress
"""

    def test_a_ticket_whose_write_failed_after_its_create_leaves_no_second_ticket_of_the_same_owner(self) -> None:
        # r7 adversary A9: New-VenueTicket created the file, its write or flush then threw, and the next tick's ticket was returned while the first stayed in the line: the batch queued behind itself.
        mod = self.seam_module("try { $fs.Write($bytes, 0, $bytes.Length); $fs.Flush($true) } finally { $fs.Dispose() }\n        } catch {",
                               "try { $fs.Write($bytes, 0, $bytes.Length); if (-not $script:SeamFlushed) { $script:SeamFlushed = $true; throw 'flush boom' }; $fs.Flush($true) } finally { $fs.Dispose() }\n        } catch {")
        r = self.ps(self.SEAM_A9, module=mod)
        self.assertEqual((r["files"], r["rows"]), (1, 1), f"the failed first ticket was left in the line: {r}")

    UNICODE_DIGITS = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d
$dir = Split-Path -Parent $A.path
$arabic = [string]::new([char]0x0661, 19)
$tmp = Join-Path $dir ($arabic + '-p123-456.ticket.json.' + ('a' * 32) + '.tmp')
$odd = Join-Path $dir ($arabic + '-p123-456.ticket.json')
foreach ($p in @($tmp, $odd)) { [IO.File]::WriteAllText($p, 'x') }
(Get-Item -LiteralPath $tmp).LastWriteTimeUtc = [DateTime]::UtcNow.AddMinutes(-10)
(Get-Item -LiteralPath $odd).LastWriteTimeUtc = [DateTime]::UtcNow.AddMinutes(-10)
$threw = ''; $r = $null
try { $r = Request-VenueClaim -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Ticket $A } catch { $threw = $_.Exception.Message -replace '\\s+', ' ' }
[pscustomobject]@{ threw = $threw; state = [string]$r.state; tmpKept = (Test-Path -LiteralPath $tmp) } | ConvertTo-Json -Compress
"""

    def test_ticket_and_temp_names_match_ascii_digits_only(self) -> None:
        # r7 adversary A10 (advisory): \\d matches Unicode digits in .NET: a file named with Arabic-Indic digits passed the temp sweeper (and was deleted) and made the ticket listing throw on [int64].
        r = self.ps(self.UNICODE_DIGITS)
        self.assertEqual(r["threw"], "", "a foreign file named with non-ASCII digits broke the ticket listing")
        self.assertTrue(r["tmpKept"], "the sweeper deleted a file whose name is not the writer's ASCII shape")

    UNKNOWN_PHASE = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$out = [ordered]@{}
foreach ($shape in @('null', 'missing', 'trailing-space', 'other', 'array', 'soft-hyphen')) {
  $text = [IO.File]::ReadAllText($A.path)
  $new = switch ($shape) { 'null' { $text -replace '"phase":"waiting"', '"phase":null' } 'missing' { $text -replace ',"phase":"waiting"', '' } 'trailing-space' { $text -replace '"phase":"waiting"', '"phase":"cooldown "' } 'array' { $text -replace '"phase":"waiting"', '"phase":["waiting"]' } 'soft-hyphen' { $text -replace '"phase":"waiting"', '"phase":"wait­ing"' } default { $text -replace '"phase":"waiting"', '"phase":"later"' } }
  [IO.File]::WriteAllText($A.path, $new)
  $r = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B
  $out[$shape] = [string]$r.state
  if ($r.granted) { [void](Release-VenueClaim -Venue bachelor -Nonce $r.claim.nonce -ClaimDir $d) }
  [IO.File]::WriteAllText($A.path, $text)
}
[pscustomobject]$out | ConvertTo-Json -Compress
"""

    def test_a_ticket_whose_stored_phase_is_not_a_known_ready_phase_does_not_block_a_ready_waiter(self) -> None:
        # r7 adversary A13 (advisory): the readiness filter excluded only the string cooldown, so a null, missing or unknown stored phase counted as ready and blocked the line.
        r = self.ps(self.UNKNOWN_PHASE)
        # r7 A10: also a phase that is an array of the ready one, or the ready one with a soft hyphen inside (culture-aware comparison called it equal)
        self.assertEqual(r, {"null": "TAKEN", "missing": "TAKEN", "trailing-space": "TAKEN", "other": "TAKEN", "array": "TAKEN", "soft-hyphen": "TAKEN"}, "an unknown phase counted as ready")

    def test_the_cooldown_wait_is_measured_on_a_monotonic_clock_and_no_claim_request_starts_past_the_deadline(self) -> None:
        # r7 adversary A7: the wait and its heartbeat cadence differenced the wall clock ([DateTime]::UtcNow - $waitEndUtc), so a runner clock step of +1600 s ended a 1800 s cooldown early (the claim
        # taken with the agent's cooldown still running) and a -600 s step lengthened it. A5: ticket work that carried the clock to -DeadlineUtc must not be followed by a claim request.
        run = LEASE_RUNNER.read_text(encoding="utf-8")
        wait = run[run.index("$beatStaleSec = "):run.index("# (1) the claim, once per batch")]
        self.assertIn("$waitClock = [Diagnostics.Stopwatch]::StartNew()", wait, "the wait is not measured on a monotonic clock")
        self.assertNotIn("$waitEndUtc", wait, "the wait end is still a wall-clock instant")
        self.assertNotRegex(wait, r"\[DateTime\]::UtcNow\s*-\s*\$|\$(?!deadline)[A-Za-z]+\s*-\s*\[DateTime\]::UtcNow", "a wall-clock difference measures the wait (only the absolute -DeadlineUtc is compared with it)")
        self.assertRegex(wait, r"if \(\[DateTime\]::UtcNow -ge \$deadline\) \{\s*\$b\.endReason = 'DEADLINE'", "no deadline check after the wait and its ticket work")
        mod = MODULE.read_text(encoding="utf-8")
        flip = mod[mod.index("$flipClock = "):mod.index("if ($flip -ceq 'LOST')")]
        self.assertNotIn("[DateTime]::UtcNow", flip, "the 2 s flip retry reads the wall clock")

    def test_a_ticket_call_that_was_given_up_on_is_part_of_the_cooldown_wait_not_added_to_it(self) -> None:
        # r7 adversary A5: creation of the cooldown ticket that gave no answer in its 5 s was followed by the whole wait again (Start-Sleep -Seconds $bw.waitSec), so the first claim request
        # came waitSec + 5 s after BATCH_WAIT. Here creation of the cooldown ticket takes 8 s (a seam in a module copy; the call is given up on at 5 s): the claim is asked for about waitSec after BATCH_WAIT.
        import re
        import shutil
        text = MODULE.read_text(encoding="utf-8")
        anchor = "    New-Item -ItemType Directory -Force -Path $dir | Out-Null\n    $ownerStart = Get-VenueProcessStartUtc $OwnerPid"
        self.assertEqual(text.count(anchor), 1, "slow-creation anchor moved")
        runner = copy_with_siblings(LEASE_RUNNER, Path(tempfile.mkdtemp(prefix="slow-", dir=self.case)))
        (runner.parent / MODULE.name).write_text(text.replace(anchor, "    if ($Phase -ceq 'cooldown' -and $env:SEAM_SLOW_COOLDOWN_TICKET) { Start-Sleep -Seconds 8 }\n" + anchor), encoding="utf-8")
        (runner.parent.parent / "bachelor").mkdir(exist_ok=True)
        shutil.copy2(DV.parent / "bachelor" / "ultra-magnus-agent.ps1", runner.parent.parent / "bachelor" / "ultra-magnus-agent.ps1")
        spec_b = self.tmp / "fx-b.json"
        spec_b.write_text(json.dumps({"schema": "mlv-app/dual-venue-leg/v1", "card": "TEST-CARD", "legId": "fx-b", "backends": ["cpu", "cuda"], "scaleFactor": 1}), encoding="utf-8")
        p = self.start_batch("G", claim_poll=1, specs=f"{self.spec},{spec_b}", extra=("-TicketBeatSec", "1"), cooldown="22", runner=runner, FAKE_LEASE_REMAIN="70,2700", FAKE_LEG_REMAIN="50,2600", SEAM_SLOW_COOLDOWN_TICKET="1")
        try:
            self.wait_for(lambda: "CLAIM_TAKEN batch=2" in self.batch_log(p), "batch 2's claim", timeout=170)
        except AssertionError as exc:
            self.fail(f"{exc}\n{self.batch_log(p)}")
        log = self.batch_log(p)
        self.assertIn("TICKET_UNAVAILABLE batch=2", log, f"the slow-creation seam did not bite\n{log}")
        def at(pattern: str) -> datetime:
            m = re.search(pattern, log)
            self.assertIsNotNone(m, f"{pattern}\n{log}")
            return datetime.strptime(m.group(1), "%Y-%m-%dT%H:%M:%SZ")
        wait_sec = float(re.search(r"BATCH_WAIT batch=2 reason=\S+ waitSec=([\d.]+)", log).group(1))
        waited = (at(r"(?m)^(\S+) CLAIM_TAKEN batch=2 ") - at(r"(?m)^(\S+) BATCH_WAIT batch=2 ")).total_seconds()
        self.assertLessEqual(waited, wait_sec + 3, f"the claim was asked for {waited} s after BATCH_WAIT, the wait being {wait_sec} s: the ticket call that gave no answer was slept on top of it\n{log}")
        p.wait(timeout=180)

    def test_the_claim_keeper_is_stopped_at_once_when_a_refusal_was_recorded_before_it_started(self) -> None:
        # r7 adversary A8: Enable-WriteSuppression stops a keeper only when $script:keeperLive; the TICKET_TAKEN log (before the keeper) and the TICKET_ENDED log (before keeperLive was set) can find an
        # output alias, so the keeper then started (or ran) with the refusal recorded and rewrote the claim in place until the finally. keeperLive is now set before the ticket log, and a refusal already on stops the keeper at once.
        # r7 A11: and with a refusal already recorded no keeper is started at all (a started one could renew the claim once before any check)
        run = LEASE_RUNNER.read_text(encoding="utf-8")
        start = run.index("if ($script:RunOutputAliased) {\n        $claimKeeper = $null")
        region = run[start:start + 1800]
        self.assertLess(region.index("$claimKeeper = Start-VenueClaimKeeper"), region.index("$script:keeperLive = $true"))
        self.assertLess(region.index("$script:keeperLive = $true"), region.index("Close-BatchTicket 'claim-granted'"), "keeperLive is set after the ticket log that can find the alias")
        self.assertLess(region.index("$script:RunOutputAliased"), region.index("$claimKeeper = Start-VenueClaimKeeper"), "the keeper is started before the recorded refusal is asked")
        self.assertEqual(run.count("Start-VenueClaimKeeper -Venue"), 1, "a second keeper start site")

    # ---- r7, second iteration: the adversary pass on 7786b1d3 (A1 .. A15, A17) ----

    def seam_text(self, *pairs: tuple[str, str]) -> Path:
        text = MODULE.read_text(encoding="utf-8")
        for anchor, replacement in pairs:
            self.assertEqual(text.count(anchor), 1, f"seam anchor moved: {anchor!r}")
            text = text.replace(anchor, replacement)
        return copy_with_siblings(MODULE, Path(tempfile.mkdtemp(prefix="seam-", dir=self.case)), text)

    SEAM_A2B = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Phase cooldown -StaleAfterSec 600 -OwnerPid @@S@@
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$job = Start-Job -ArgumentList $B, $d, '@@SEAMMOD@@', '@@MARK@@' -ScriptBlock { param($B, $d, $m, $mark) $env:SEAM_MARK = $mark; Import-Module $m -Force -DisableNameChecking; Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B }
$t0 = [DateTime]::UtcNow
while (-not (Test-Path -LiteralPath '@@MARK@@') -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 60) { Start-Sleep -Milliseconds 50 }
$flip = Update-VenueTicket -Ticket $A -Phase 'waiting'
$fs = [IO.File]::Open($A.path, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
Start-Sleep -Milliseconds 3000
$fs.Dispose()
$r = Receive-Job $job -Wait -AutoRemoveJob
[pscustomobject]@{ flip = $flip; state = [string]$r.state; granted = [bool]$r.granted; claimExists = (Test-Path -LiteralPath (Join-Path $d 'bachelor.claim.json')) } | ConvertTo-Json -Compress
"""

    def test_an_older_ticket_that_became_ready_is_found_even_when_its_file_is_busy_at_the_check_after_a_grant(self) -> None:
        # r7 pass 1 A2 (blocker): the census made after a grant had no re-read of a briefly unreadable older ticket, so it skipped A (no parsed phase) and kept the grant that A is owed.
        mark = self.case / "seam-a2b-mark.txt"
        mod = self.seam_module("    $r = Invoke-VenueClaimAttempt @attemptArgs\n", "    [IO.File]::WriteAllText($env:SEAM_MARK, '1'); Start-Sleep -Milliseconds 2500\n    $r = Invoke-VenueClaimAttempt @attemptArgs\n")
        r = self.ps(self.SEAM_A2B.replace("@@S@@", str(self.sleeper().pid)).replace("@@SEAMMOD@@", str(mod)).replace("@@MARK@@", str(mark)))   # A belongs to another process (r8 rule 1)
        self.assertEqual((r["state"], r["granted"], r["claimExists"]), ("QUEUED", False, False), f"the grant was kept although the older ticket was ready (its file only busy for a moment): {r}")

    SEAM_A3B = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Phase cooldown -StaleAfterSec 600
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$job = Start-Job -ArgumentList $B, $d, '@@SEAMMOD@@', '@@MARK@@' -ScriptBlock { param($B, $d, $m, $mark) $env:SEAM_MARK = $mark; Import-Module $m -Force -DisableNameChecking; Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B }
$t0 = [DateTime]::UtcNow
while (-not (Test-Path -LiteralPath '@@MARK@@') -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 60) { Start-Sleep -Milliseconds 50 }
$flip = Update-VenueTicket -Ticket $A -Phase 'waiting'
$cp = Join-Path $d 'bachelor.claim.json'
$hold = $null
while ($null -eq $hold -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 60) { try { $hold = [IO.File]::Open($cp, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read) } catch { Start-Sleep -Milliseconds 2 } }
Start-Sleep -Milliseconds 9000
$hold.Dispose()
$r = Receive-Job $job -Wait -AutoRemoveJob
$claim = $null; if (Test-Path -LiteralPath $cp) { $claim = (Get-Content -LiteralPath $cp -Raw | ConvertFrom-Json).nonce }
[pscustomobject]@{ flip = $flip; state = [string]$r.state; granted = [bool]$r.granted; claimExists = [bool]$claim; ours = ($claim -and $r.claim -and $claim -ceq $r.claim.nonce) } | ConvertTo-Json -Compress
"""

    def test_a_grant_that_cannot_be_given_back_is_kept_not_leaked_as_a_queued_answer(self) -> None:
        # r7 pass 1 A3 (blocker): the give-back's answer was discarded, so a reader of the claim file that refused the release left the claim naming B while B was told QUEUED (and nobody owned its nonce).
        mark = self.case / "seam-a3b-mark.txt"
        # the seam keeps the claim standing for 1.5 s after its creation (so the observer reliably opens it) and the observer holds it for 9 s, longer than every give-back attempt together
        mod = self.seam_module("    $r = Invoke-VenueClaimAttempt @attemptArgs\n", "    [IO.File]::WriteAllText($env:SEAM_MARK, '1'); Start-Sleep -Milliseconds 2500\n    $r = Invoke-VenueClaimAttempt @attemptArgs\n    if ($r.granted) { Start-Sleep -Milliseconds 1500 }\n")
        r = self.ps(self.SEAM_A3B.replace("@@SEAMMOD@@", str(mod)).replace("@@MARK@@", str(mark)))
        self.assertEqual((r["state"], r["granted"], r["ours"]), ("TAKEN", True, True), f"a claim that could not be given back was not handed over (a QUEUED answer while the claim still names this owner leaks it): {r}")

    LOCK_JOB = """
Set-Location -LiteralPath '@@CASE@@'
$job = Start-Job -ArgumentList '@@MOD@@', '@@ABS@@', '@@MARK@@' -ScriptBlock { param($m, $abs, $mark) Import-Module $m -Force -DisableNameChecking; $got = & (Get-Module VenueChain) { param($p) $l = Enter-VenueTicketLock -TicketPath $p -TimeoutMs 400; $ok = ($null -ne $l); Exit-VenueTicketLock $l; $ok } $abs; [IO.File]::WriteAllText($mark, [string]$got) }
$held = & (Get-Module VenueChain) { param($p) Enter-VenueTicketLock -TicketPath $p -TimeoutMs 500 } '.\\claims\\bachelor.tickets\\x.ticket.json'
Wait-Job $job | Out-Null; Receive-Job $job | Out-Null; Remove-Job $job
& (Get-Module VenueChain) { param($l) Exit-VenueTicketLock $l } $held
[pscustomobject]@{ held = ($null -ne $held); otherGotIt = ([IO.File]::ReadAllText('@@MARK@@') -eq 'True') } | ConvertTo-Json -Compress
"""

    def test_the_ticket_lock_is_the_same_for_a_relative_and_an_absolute_spelling_of_the_claim_folder(self) -> None:
        # r7 pass 1 A4 (blocker): the mutex was keyed on the spelling of the directory, so a heartbeat given a relative ClaimDir and a reaper that spells it absolutely (FileInfo.FullName) did not exclude each other.
        mark = self.case / "lock-mark.txt"
        absolute = self.claims / "bachelor.tickets" / "x.ticket.json"
        (self.claims / "bachelor.tickets").mkdir(parents=True, exist_ok=True)   # the lock file lives in the ticket folder, which exists once a ticket does
        script = self.LOCK_JOB.replace("@@CASE@@", str(self.case)).replace("@@MOD@@", str(MODULE)).replace("@@ABS@@", str(absolute)).replace("@@MARK@@", str(mark))
        r = self.ps(script)
        self.assertTrue(r["held"], "the first spelling did not get the lock")
        self.assertFalse(r["otherGotIt"], "the other spelling of the same folder got the lock too: the two do not exclude each other")

    SEAM_A6B = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Phase cooldown -StaleAfterSec 600
$r = Update-VenueTicket -Ticket $A -Phase 'waiting' -BudgetSec 0.3
$phase = (Get-Content -LiteralPath $A.path -Raw | ConvertFrom-Json).phase
[pscustomobject]@{ result = [string]$r; phase = $phase } | ConvertTo-Json -Compress
"""

    def test_an_update_whose_budget_ended_during_the_temp_write_publishes_nothing(self) -> None:
        # r7 pass 1 A6: the budget was sampled before the lock and not again, so a slow temp write ended with a publish after the budget (a flip that landed at 2.5 s of a 2 s request).
        mod = self.seam_text(("try { $fs.Write($Bytes, 0, $Bytes.Length); $fs.Flush($true) } finally { $fs.Dispose() }", "Start-Sleep -Milliseconds 600; try { $fs.Write($Bytes, 0, $Bytes.Length); $fs.Flush($true) } finally { $fs.Dispose() }"))
        r = self.ps(self.SEAM_A6B, module=mod)
        self.assertEqual((r["result"], r["phase"]), ("BUSY", "cooldown"), f"the update published after its budget: {r}")
        self.assertIn("[Math]::Floor", MODULE.read_text(encoding="utf-8")[MODULE.read_text(encoding="utf-8").index("function Get-VenueBackoffMs"):][:700], "the back-off is cast ([int]0.6 is 1), not floored")

    ADOPT = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -Purpose 'P batch 1' -ClaimDir $d -Phase cooldown -StaleAfterSec 600
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$r = Request-VenueClaim -Venue bachelor -RunDir 'run-A' -Purpose 'P batch 1' -ClaimDir $d -UseTicket
$files = @(Get-ChildItem -LiteralPath (Split-Path -Parent $A.path) -Filter '*.ticket.json' -File | ForEach-Object { $_.Name }).Count
$phase = (Get-Content -LiteralPath $A.path -Raw | ConvertFrom-Json).phase
[pscustomobject]@{ adopted = ($r.ticket.name -ceq $A.name); state = [string]$r.state; files = $files; phase = $phase } | ConvertTo-Json -Compress
"""

    def test_a_ticket_this_owner_already_made_for_this_run_is_taken_over_not_queued_behind_by_a_second_one(self) -> None:
        # r7 pass 1 A7: the batch gave up on the creating call (5 s) after the ticket file was written, kept no reference, and its first claim request made a SECOND, later ticket: it queued behind a younger waiter
        # and behind itself. A request with no ticket now takes over the owner's own live ticket for the same run directory and purpose.
        r = self.ps(self.ADOPT)
        self.assertTrue(r["adopted"], f"a second ticket was made beside the owner's own: {r}")
        self.assertEqual((r["files"], r["phase"], r["state"]), (2, "waiting", "TAKEN"), r)

    SEAM_A9B = """
$job = Start-Job -ArgumentList '@@SEAMMOD@@', $d, '@@MARK@@' -ScriptBlock { param($m, $d, $mark) $env:SEAM_MARK = $mark; Import-Module $m -Force -DisableNameChecking; $A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d; $A.name }
$t0 = [DateTime]::UtcNow
while (-not (Test-Path -LiteralPath '@@MARK@@') -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 60) { Start-Sleep -Milliseconds 10 }
$ticketFile = @(Get-ChildItem -LiteralPath (Join-Path $d 'bachelor.tickets') -Filter '*.ticket.json' -File)[0].FullName
$hold = [IO.File]::Open($ticketFile, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
Start-Sleep -Milliseconds 700
$hold.Dispose()
$name = Receive-Job $job -Wait -AutoRemoveJob
$files = @(Get-ChildItem -LiteralPath (Join-Path $d 'bachelor.tickets') -Filter '*.ticket.json' -File | ForEach-Object { $_.Name })
[pscustomobject]@{ files = $files.Count; returned = [string]$name; returnedExists = ($files -contains [string]$name) } | ConvertTo-Json -Compress
"""

    def test_a_ticket_whose_write_failed_is_taken_back_even_when_a_reader_holds_it_for_a_moment(self) -> None:
        # r7 pass 1 A9: the rollback's delete was tried once and its failure swallowed, so a reader holding the half-made file left it standing beside the next tick's ticket (a batch queued behind itself).
        mod = self.seam_text(("try { $fs.Write($bytes, 0, $bytes.Length); $fs.Flush($true) } finally { $fs.Dispose() }\n        } catch {",
                              "try { $fs.Write($bytes, 0, $bytes.Length); if (-not $script:SeamFlushed) { $script:SeamFlushed = $true; throw 'flush boom' }; $fs.Flush($true) } finally { $fs.Dispose() }\n        } catch { if ($made -and $env:SEAM_MARK -and -not (Test-Path -LiteralPath $env:SEAM_MARK)) { [IO.File]::WriteAllText($env:SEAM_MARK, '1'); Start-Sleep -Milliseconds 300 }"))
        r = self.ps(self.SEAM_A9B.replace("@@SEAMMOD@@", str(mod)).replace("@@MARK@@", str(self.case / "seam-a9b-mark.txt")))
        self.assertEqual(r["files"], 1, f"the failed first ticket stayed beside the next one: {r}")
        self.assertTrue(r["returnedExists"], r)

    def test_a_ticket_dated_far_in_the_past_does_not_break_the_listing_or_cost_a_grant(self) -> None:
        # r7 pass 1 A12 (and A17): the age of a ticket dated 1900 overflowed [int], and a file named with a 19-digit tick above Int64.MaxValue overflowed [int64]: either threw out of the census, after a claim was already granted.
        r = self.ps("""
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -NowUtc '1900-01-01T00:00:00Z'
$dir = Split-Path -Parent $A.path
[IO.File]::WriteAllText((Join-Path $dir '9999999999999999999-p1-1.ticket.json'), '')
[IO.File]::WriteAllText((Join-Path $dir '0000000000000000001-p79228162514264337593543950336-1.ticket.json'), '')
$threw = ''; $rows = 0
try { $rows = @(Get-VenueTickets -Venue bachelor -ClaimDir $d).Count } catch { $threw = $_.Exception.Message -replace '\\s+', ' ' }
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$g = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B
[pscustomobject]@{ threw = $threw; rows = $rows; state = [string]$g.state; granted = [bool]$g.granted } | ConvertTo-Json -Compress
""")
        self.assertEqual(r["threw"], "", "the ticket listing threw")
        self.assertEqual((r["state"], r["granted"]), ("TAKEN", True), r)

    SWEEP_LOCK = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d
$dir = Split-Path -Parent $A.path
$tmp = Join-Path $dir ($A.name + '.' + ('c' * 32) + '.tmp')
[IO.File]::WriteAllText($tmp, 'x')
(Get-Item -LiteralPath $tmp).LastWriteTimeUtc = [DateTime]::UtcNow.AddMinutes(-10)
$job = Start-Job -ArgumentList '@@MOD@@', $A.path, '@@MARK@@' -ScriptBlock { param($m, $p, $mark) Import-Module $m -Force -DisableNameChecking; $l = & (Get-Module VenueChain) { param($p) Enter-VenueTicketLock -TicketPath $p -TimeoutMs 1000 } $p; [IO.File]::WriteAllText($mark, '1'); Start-Sleep -Milliseconds 2500; & (Get-Module VenueChain) { param($l) Exit-VenueTicketLock $l } $l }
$t0 = [DateTime]::UtcNow
while (-not (Test-Path -LiteralPath '@@MARK@@') -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 60) { Start-Sleep -Milliseconds 20 }
& (Get-Module VenueChain) { param($d) Remove-VenueOrphanTicketTemps -Venue bachelor -ClaimDir $d } $d
$keptWhileHeld = Test-Path -LiteralPath $tmp
Wait-Job $job | Out-Null; Remove-Job $job -Force
& (Get-Module VenueChain) { param($d) Remove-VenueOrphanTicketTemps -Venue bachelor -ClaimDir $d } $d
[pscustomobject]@{ keptWhileHeld = $keptWhileHeld; goneAfter = -not (Test-Path -LiteralPath $tmp) } | ConvertTo-Json -Compress
"""

    def test_the_orphan_temp_sweep_leaves_a_temp_alone_while_a_publisher_holds_the_ticket_lock(self) -> None:
        # r7 pass 1 A14: the sweep judged a temp by its age alone, so a live heartbeat paused (or a wall clock stepped) between its temp and its rename lost its temp, and its update ended BUSY.
        r = self.ps(self.SWEEP_LOCK.replace("@@MOD@@", str(MODULE)).replace("@@MARK@@", str(self.case / "sweep-mark.txt")))
        self.assertTrue(r["keptWhileHeld"], "the sweep deleted a temp while a publisher held the ticket lock")
        self.assertTrue(r["goneAfter"], "the sweep no longer reaps a real orphan once the lock is free")

    def test_the_lease_batch_ticket_calls_keep_clear_of_the_deadline_and_a_failed_end_is_tried_again(self) -> None:
        # r7 pass 1 A5: a ticket call (a 5 s worker) is started only with more than 6 s left before -DeadlineUtc (creation, heartbeat and retake). A8: a ticket whose end was BUSY or unanswered is kept and ended again at the next batch.
        run = LEASE_RUNNER.read_text(encoding="utf-8")
        wait = run[run.index("$beatStaleSec = "):run.index("# (1) the claim, once per batch")]
        self.assertEqual(wait.count("($deadline - [DateTime]::UtcNow).TotalSeconds -gt 6.0") + wait.count("($deadline - [DateTime]::UtcNow).TotalSeconds -le 6.0"), 3, "a ticket call in the wait is not guarded by the room before the deadline")
        close = run[run.index("function Close-BatchTicket"):run.index("function Invoke-BatchTicketCall")]
        self.assertIn("-cnotin @('REMOVED', 'ABSENT', 'CHANGED')", close, "the reference is dropped whatever the end's answer was")
        self.assertIn("$script:strandedTickets.Add($t)", close, "a ticket whose end was not confirmed is dropped with the batch's reference")
        self.assertEqual(run.count("Invoke-StrandedTicketRetry '"), 3, "a stranded ticket is not tried again at the top of the batch loop, in the cooldown wait and in the claim poll")

    def test_a_ticket_phase_log_line_that_cannot_be_written_never_stops_the_chain(self) -> None:
        # r7 pass 1 A15: the new TICKET_PHASE_* and note log lines went through L, which throws when the chain log cannot be appended to (the pre-claim probe then never ran).
        chain = (DV / "Invoke-VenueChain.ps1").read_text(encoding="utf-8")
        for line in chain.splitlines():
            if 'L "TICKET_PHASE_$pf' in line or 'L "$($req.note)' in line:
                self.assertIn("try { L ", line, f"an unguarded log line: {line.strip()[:120]}")

    # ---- r7, second fix iteration: the adversary pass on 04d1455e (A1 A2 A3 A5 A7; A4 is DISTINGUISHED in the PR body) ----

    JUNCTION_LOCK = """
$real = Join-Path $d 'bachelor.tickets'
New-Item -ItemType Junction -Path '@@ALIAS@@' -Target $real | Out-Null
$job = Start-Job -ArgumentList '@@MOD@@', '@@VIAALIAS@@', '@@MARK@@' -ScriptBlock { param($m, $p, $mark) Import-Module $m -Force -DisableNameChecking; $got = & (Get-Module VenueChain) { param($p) $l = Enter-VenueTicketLock -TicketPath $p -TimeoutMs 400; $ok = ($null -ne $l); Exit-VenueTicketLock $l; $ok } $p; [IO.File]::WriteAllText($mark, [string]$got) }
$held = & (Get-Module VenueChain) { param($p) Enter-VenueTicketLock -TicketPath $p -TimeoutMs 500 } (Join-Path $real 'x.ticket.json')
Wait-Job $job | Out-Null; Receive-Job $job | Out-Null; Remove-Job $job
& (Get-Module VenueChain) { param($l) Exit-VenueTicketLock $l } $held
[pscustomobject]@{ held = ($null -ne $held); otherGotIt = ([IO.File]::ReadAllText('@@MARK@@') -eq 'True') } | ConvertTo-Json -Compress
"""

    def test_the_ticket_lock_is_the_same_through_a_junction_to_the_ticket_folder(self) -> None:
        # r7 pass 2 A3: the lock was keyed on the directory's spelling, so a ClaimDir that reaches the same folder through a junction did not exclude a heartbeat that used the real path. The lock is now a file
        # opened exclusively in the folder itself: the file system decides what is the same folder.
        (self.claims / "bachelor.tickets").mkdir(parents=True, exist_ok=True)
        alias = self.case / "alias"
        mark = self.case / "junction-mark.txt"
        script = self.JUNCTION_LOCK.replace("@@ALIAS@@", str(alias)).replace("@@VIAALIAS@@", str(alias / "x.ticket.json")).replace("@@MOD@@", str(MODULE)).replace("@@MARK@@", str(mark))
        r = self.ps(script)
        self.assertTrue(r["held"], "the real path did not get the lock")
        self.assertFalse(r["otherGotIt"], "the junction spelling of the same folder got the lock too")

    SEAM_A2C = f"""
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$job = Start-Job -ArgumentList $B, $d, '@@SEAMMOD@@' -ScriptBlock {{ param($B, $d, $m) Import-Module $m -Force -DisableNameChecking; Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B }}
$cp = Join-Path $d 'bachelor.claim.json'
$t0 = [DateTime]::UtcNow
while (-not (Test-Path -LiteralPath $cp) -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 60) {{ Start-Sleep -Milliseconds 5 }}
$first = (Get-Content -LiteralPath $cp -Raw -ErrorAction SilentlyContinue | ConvertFrom-Json -ErrorAction SilentlyContinue).nonce
{_ps_remove_with_retry('$cp')}
$other = Request-VenueClaim -Venue bachelor -RunDir 'run-X' -Purpose replacement -ClaimDir $d
$r = Receive-Job $job -Wait -AutoRemoveJob
[pscustomobject]@{{ state = [string]$r.state; granted = [bool]$r.granted; otherGranted = [bool]$other.granted; holder = [string]$r.claim.runDir }} | ConvertTo-Json -Compress
"""

    def test_a_grant_older_than_two_seconds_is_checked_to_still_name_this_owner_before_it_is_handed_over(self) -> None:
        # r7 pass 2 A2: the post-grant census can take long on a slow claim folder, a short claim can expire and be replaced meanwhile, and the first request still returned granted=true with its obsolete nonce.
        # The census is slowed by a seam (2.5 s inside the post-grant block) while the claim is replaced by another owner's.
        mod = self.seam_module("            $after = @(Get-VenueSettledLive -Venue $Venue -ClaimDir $ClaimDir -NowUtc $now -MyName $t.name -MyRunDir $RunDir)", "            Start-Sleep -Milliseconds 2500\n            $after = @(Get-VenueSettledLive -Venue $Venue -ClaimDir $ClaimDir -NowUtc $now -MyName $t.name -MyRunDir $RunDir)")
        r = self.ps(self.SEAM_A2C.replace("@@SEAMMOD@@", str(mod)))
        self.assertTrue(r["otherGranted"], "the scenario did not replace the claim")
        self.assertEqual((r["state"], r["granted"]), ("QUEUED", False), f"a grant whose claim another owner replaced meanwhile was handed over: {r}")

    def test_the_cooldown_wait_is_anchored_before_the_ticket_work_and_every_ticket_call_is_bounded(self) -> None:
        # adversary pass 2 A1 + A4: the wait end was measured after the ticket was created (so slow ticket I/O pushed the claim request past -DeadlineUtc), and creation and the heartbeat
        # ran inline (a stalled claim folder held the batch; a heartbeat that failed was discarded, so a lost ticket was never retaken).
        run = LEASE_RUNNER.read_text(encoding="utf-8")
        wait = run[run.index("$beatStaleSec = "):run.index("# (1) the claim, once per batch")]
        self.assertLess(wait.index("$waitStartUtc"), wait.index("New-VenueTicket"), "the wait is not anchored before the ticket is created")
        self.assertNotRegex(wait, r"(?<!-)\bNew-VenueTicket -Venue", "the cooldown ticket is created inline, unbounded")
        self.assertNotIn("[void](Update-VenueTicket", wait, "the heartbeat runs inline and its result is discarded")
        self.assertIn("TICKET_RETAKEN", wait, "a lost cooldown ticket is not retaken")
        self.assertIn("function Invoke-BatchTicketCall", run)

    def test_the_ticket_is_removed_only_after_the_claim_keeper_started(self) -> None:
        # adversary pass 2 A3: the removal sat between the claim's lapse check and Start-VenueClaimKeeper, so its time came out of the claim's renewal margin
        run = LEASE_RUNNER.read_text(encoding="utf-8")
        loop_end = run.index("$claimKeeper = Start-VenueClaimKeeper")
        self.assertEqual(run[:loop_end].count("Close-BatchTicket 'claim-granted'"), 0, "the ticket is removed before the keeper starts")
        self.assertIn("Close-BatchTicket 'claim-granted'", run[loop_end:loop_end + 1200])

    def test_the_lease_batch_header_documents_the_ticket(self) -> None:
        run = LEASE_RUNNER.read_text(encoding="utf-8")
        for needle in ("VENUE-FIFO-TICKET-BEFORE-PRECLAIM-1", "-NoTicket", "TICKET_TAKEN", "-UseTicket"):
            self.assertIn(needle, run)
        self.assertTrue(all(b < 128 for b in LEASE_RUNNER.read_bytes()), f"{LEASE_RUNNER.name} is not ASCII")

    # ---- r8: the seven module rules that settle r7's open majors (A1-A7 of the pass on bba152c0) as ONE policy ----
    # rule 1 own tickets never block their owner (A2, A7)   rule 2 last-known phase (A1)   rule 3 BUSY is not loss (A4)   rule 4 renewal margin from the claim's claimedUtc (A5)
    # rule 5 one deadline gate before EACH ticket call (A3)   rule 6 -BudgetSec bound and asked before each lock attempt, read and temp write (A6)   rule 7 the give-back's position from the post-give-back census

    OWN_STRANDED = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -Purpose 'P batch 1' -ClaimDir $d
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-A' -Purpose 'P batch 2' -ClaimDir $d
$r = Request-VenueClaim -Venue bachelor -RunDir 'run-A' -Purpose 'P batch 2' -ClaimDir $d -Ticket $B
[pscustomobject]@{ state = [string]$r.state; granted = [bool]$r.granted } | ConvertTo-Json -Compress
"""

    def test_r8_rule1_an_earlier_ready_ticket_of_the_same_process_and_run_never_blocks_its_owner(self) -> None:
        # r8 rule 1 (r7 pass 3 A2, and the r6 A9 class "a batch queued behind itself"): a stranded ticket (its removal was BUSY) of this very process and run directory stays ready in the line; the
        # next batch's ticket queued behind it. The owner's pid and start ticks are in the file NAME, so a ticket of the caller's own process and run is never the head that blocks the caller.
        r = self.ps(self.OWN_STRANDED)
        self.assertEqual((r["state"], r["granted"]), ("TAKEN", True), f"a batch queued behind its own earlier ticket: {r}")

    def test_r8_rule1_a_ticket_of_the_same_process_for_another_run_still_keeps_its_place(self) -> None:
        # the FIFO contract is untouched: only the caller's own RUN is skipped, so two runs of one process (this test, the older chain tests) still queue in arrival order.
        r = self.ps(self.OWN_STRANDED.replace("-RunDir 'run-A' -Purpose 'P batch 2' -ClaimDir $d\n$r", "-RunDir 'run-B' -Purpose 'P batch 2' -ClaimDir $d\n$r").replace("-RunDir 'run-A' -Purpose 'P batch 2' -ClaimDir $d -Ticket", "-RunDir 'run-B' -Purpose 'P batch 2' -ClaimDir $d -Ticket"))
        self.assertEqual((r["state"], r["granted"]), ("QUEUED", False), f"a younger run of the same process passed an older ready ticket: {r}")

    ADOPT_BUSY = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -Purpose 'P batch 1' -ClaimDir $d -Phase cooldown -StaleAfterSec 600
Start-Sleep -Milliseconds 30
$C = New-VenueTicket -Venue bachelor -RunDir 'run-C' -ClaimDir $d -OwnerPid @@S@@
$hold = [IO.File]::Open($A.path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::None)
$r1 = Request-VenueClaim -Venue bachelor -RunDir 'run-A' -Purpose 'P batch 1' -ClaimDir $d -UseTicket
$files = @(Get-ChildItem -LiteralPath (Split-Path -Parent $A.path) -Filter '*.ticket.json' -File).Count
$hold.Dispose()
$r2 = Request-VenueClaim -Venue bachelor -RunDir 'run-A' -Purpose 'P batch 1' -ClaimDir $d -UseTicket -Ticket $r1.ticket
$end = [string](Remove-VenueTicket -Ticket $r2.ticket)
$left = @(Get-ChildItem -LiteralPath (Split-Path -Parent $A.path) -Filter '*.ticket.json' -File).Count
[pscustomobject]@{ adopted = ($r1.ticket.name -ceq $A.name); s1 = [string]$r1.state; note = [string]$r1.note; files = $files; s2 = [string]$r2.state; g2 = [bool]$r2.granted; end = $end; left = $left } | ConvertTo-Json -Compress
"""

    def test_r8_rule1_an_own_ticket_whose_file_is_busy_is_adopted_by_its_name_never_replaced_by_a_second_one(self) -> None:
        # r8 rule 1 (r7 pass 3 A7): the original creation call is given up on, its file is busy (held exclusively), and the first claim request found no readable own ticket and made a SECOND, later one.
        # The busy file's name carries this process's pid and start ticks: it is adopted by name, kept in the line (QUEUED, the flip not landed), and once readable it is flipped and ended with its own nonce.
        s = self.sleeper()
        r = self.ps(self.ADOPT_BUSY.replace("@@S@@", str(s.pid)))
        self.assertTrue(r["adopted"], f"a second ticket was made beside the owner's own busy one: {r}")
        self.assertEqual((r["s1"], r["files"]), ("QUEUED", 2), r)
        self.assertIn("TICKET_PHASE_BUSY", r["note"], r)
        self.assertEqual((r["s2"], r["g2"], r["end"], r["left"]), ("TAKEN", True, "REMOVED", 1), f"the adopted ticket could not be flipped and ended once its file was readable: {r}")

    LAST_PHASE = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -OwnerPid @@S@@
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$seen = @(Get-VenueTickets -Venue bachelor -ClaimDir $d)
$hold = [IO.File]::Open($A.path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::None)
$r = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B
$hold.Dispose()
[pscustomobject]@{ state = [string]$r.state; granted = [bool]$r.granted; claimExists = (Test-Path -LiteralPath (Join-Path $d 'bachelor.claim.json')) } | ConvertTo-Json -Compress
"""

    def test_r8_rule2_an_older_ticket_last_seen_ready_keeps_that_phase_while_its_file_is_held(self) -> None:
        # r8 rule 2 (r7 pass 3 A1): an older READY ticket whose file is held open for longer than the settle window was skipped as "phase unknown" and a younger waiter took the claim. A ticket
        # this process has read keeps its last-known phase while busy. (One never read stays "phase unknown, not ready": test_a_ticket_being_rewritten_whose_phase_cannot_be_read pins that.)
        s = self.sleeper()
        r = self.ps(self.LAST_PHASE.replace("@@S@@", str(s.pid)))
        self.assertEqual((r["state"], r["granted"], r["claimExists"]), ("QUEUED", False, False), f"a younger waiter passed an older ticket last seen ready: {r}")

    def test_r8_rule2_a_cooldown_ticket_last_seen_not_ready_never_blocks_while_busy(self) -> None:
        s = self.sleeper()
        r = self.ps(self.LAST_PHASE.replace("@@S@@", str(s.pid)).replace("-ClaimDir $d -OwnerPid", "-ClaimDir $d -Phase cooldown -StaleAfterSec 600 -OwnerPid"))
        self.assertEqual((r["state"], r["granted"]), ("TAKEN", True), f"a ticket last seen in cooldown blocked a ready waiter: {r}")

    def test_r8_rule3_a_busy_ownership_read_after_a_failed_give_back_is_not_a_loss(self) -> None:
        # r8 rule 3 (r7 pass 3 A4): five give-backs answered BUSY (a reader holding the claim file with no share at all) and the ownership read that follows was BUSY too: B was told QUEUED while the file
        # still named B. Only a positive different nonce, or FREE / STALE, is a loss.
        mark = self.case / "seam-a4-mark.txt"
        mod = self.seam_module("    $r = Invoke-VenueClaimAttempt @attemptArgs\n", "    [IO.File]::WriteAllText($env:SEAM_MARK, '1'); Start-Sleep -Milliseconds 2500\n    $r = Invoke-VenueClaimAttempt @attemptArgs\n    if ($r.granted) { Start-Sleep -Milliseconds 1500 }\n")
        script = self.SEAM_A3B.replace("@@SEAMMOD@@", str(mod)).replace("@@MARK@@", str(mark)).replace("[IO.FileAccess]::Read, [IO.FileShare]::Read", "[IO.FileAccess]::Read, [IO.FileShare]::None")
        self.assertIn("[IO.FileShare]::None", script.split("$cp = ")[1], "the scenario's observer must hold the claim file with no share")
        r = self.ps(script)
        self.assertEqual((r["state"], r["granted"], r["ours"]), ("TAKEN", True, True), f"a BUSY ownership read was counted as the claim's loss: {r}")

    def test_r8_rule4_the_claim_age_is_read_from_the_claims_own_claimedutc(self) -> None:
        # r8 rule 4 (r7 pass 3 A5): the lease batch measured the renewal margin from AFTER Request-VenueClaim returned, so a long census inside the request ate the margin unseen.
        r = self.ps("""
$now = [DateTime]::UtcNow
$old = [pscustomobject]@{ claimedUtc = $now.AddSeconds(-63).ToString('o') }
$none = [pscustomobject]@{ claimedUtc = 'not a date' }
[pscustomobject]@{ age = [double](Get-VenueClaimAgeSec -Claim $old -NowUtc $now); bad = ($null -eq (Get-VenueClaimAgeSec -Claim $none -NowUtc $now)); nul = ($null -eq (Get-VenueClaimAgeSec -Claim $null -NowUtc $now)) } | ConvertTo-Json -Compress
""")
        self.assertAlmostEqual(r["age"], 63.0, delta=0.01)
        self.assertTrue(r["bad"] and r["nul"], "an unreadable claimedUtc must answer $null (the caller then keeps its own measure)")
        run = LEASE_RUNNER.read_text(encoding="utf-8")
        at = run.index("$guardSec = ([DateTime]::UtcNow - $grantReadUtc).TotalSeconds")
        self.assertIn("Get-VenueClaimAgeSec", run[at:at + 700], "the renewal margin is not measured from the claim's own claimedUtc")

    def test_r8_rule5_a_ticket_call_is_gated_on_the_deadline_immediately_before_it_starts(self) -> None:
        # r8 rule 5 (r7 pass 3 A3): the room before -DeadlineUtc was asked once per loop turn, so a stranded retry then the heartbeat both started inside one turn. The gate sits in Invoke-BatchTicketCall,
        # the one place every worker-run ticket call (create, heartbeat, end, stranded retry, retake) starts from.
        import re
        run = LEASE_RUNNER.read_text(encoding="utf-8")
        helper = re.search(r"function Invoke-BatchTicketCall.*?\n}\n", run, re.S)
        self.assertIsNotNone(helper)
        script = ("$ErrorActionPreference = 'Stop'\n" f"Import-Module '{MODULE}' -Force -DisableNameChecking\n$here = '{DV}'\n" + helper.group(0) + "\n"
                  "$out = [ordered]@{}\n"
                  "$deadline = [DateTime]::UtcNow.AddSeconds(3)\n$sw = [Diagnostics.Stopwatch]::StartNew()\n$near = Invoke-BatchTicketCall '1' @{}\n$out.nearMs = $sw.Elapsed.TotalMilliseconds; $out.nearAnswered = [bool]$near.answered; $out.nearError = [string]$near.error\n"
                  "$deadline = [DateTime]::UtcNow.AddSeconds(60)\n$far = Invoke-BatchTicketCall '1' @{}\n$out.farAnswered = [bool]$far.answered\n[pscustomobject]$out | ConvertTo-Json -Compress\n")
        f = self.case / "gate.ps1"
        f.write_text(script, encoding="utf-8")
        p = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(f)], capture_output=True, text=True, timeout=120)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        r = json.loads([l for l in p.stdout.splitlines() if l.strip()][-1])
        self.assertFalse(r["nearAnswered"], f"a ticket call started with 3 s left before the deadline: {r}")
        self.assertLess(r["nearMs"], 1500, r)
        self.assertIn("NO_ROOM", r["nearError"], r)
        self.assertTrue(r["farAnswered"], f"the gate refused a call with 60 s left: {r}")

    def test_r8_rule5_a_claim_granted_by_the_first_inline_request_at_or_after_the_deadline_is_released_not_used(self) -> None:
        run = LEASE_RUNNER.read_text(encoding="utf-8")
        self.assertEqual(run.count("$lateGrant = "), 1, "the late-grant gate before the guard is missing or doubled")
        at = run.index("$lateGrant = ")
        self.assertLess(at, run.index("$claimGuardSec = [double]($ClaimTtlSec"), "the late-grant gate must sit before the claim guard")
        self.assertIn("[DateTime]::UtcNow -ge $deadline", run[at:at + 200])

    def test_r8_rule6_the_ticket_update_budget_is_bounded_to_zero_through_3600_seconds(self) -> None:
        # r8 rule 6 (r7 pass 3 A8): -BudgetSec accepted NaN, -1 and Infinity, which supplied no finite cutoff (and NaN / -1 bypassed the positive-budget checks).
        r = self.ps("""
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d
$out = [ordered]@{}
foreach ($v in @('NaN', '-1', 'Infinity', '3601', '0', '2.5', '3600')) {
  $bad = $false
  try { $null = Update-VenueTicket -Ticket $A -Phase 'waiting' -BudgetSec ([double]::Parse($v, [Globalization.CultureInfo]::InvariantCulture)) } catch { $bad = ($_.Exception.Message -match 'BudgetSec|range|Range|validat') }
  $out["v$v"] = $bad
}
[pscustomobject]$out | ConvertTo-Json -Compress
""")
        for refused in ("vNaN", "v-1", "vInfinity", "v3601"):
            self.assertTrue(r[refused], f"-BudgetSec {refused[1:]} was accepted: {r}")
        for accepted in ("v0", "v2.5", "v3600"):
            self.assertFalse(r[accepted], f"-BudgetSec {accepted[1:]} was refused: {r}")

    BUDGET_SEAM = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Phase cooldown -StaleAfterSec 600
$env:SEAM_READ = '@@READ@@'; $env:SEAM_TMP = '@@TMP@@'
$r = Update-VenueTicket -Ticket $A -Phase 'waiting' -BudgetSec 0.2
$phase = (Get-Content -LiteralPath $A.path -Raw | ConvertFrom-Json).phase
[pscustomobject]@{ result = [string]$r; phase = $phase; read = (Test-Path -LiteralPath '@@READ@@'); tmp = (Test-Path -LiteralPath '@@TMP@@') } | ConvertTo-Json -Compress
"""

    def test_r8_rule6_no_ticket_read_starts_after_the_budget_ended_while_the_lock_was_taken(self) -> None:
        # r8 rule 6 (r7 pass 3 A6): the budget was asked at the top of an attempt and before the publish, not before the read that follows a lock taken late.
        mod = self.seam_text(("if ($null -eq $lock) { continue }", "if ($null -eq $lock) { continue }; Start-Sleep -Milliseconds 500"),
                             ("$fs = [IO.File]::Open($Ticket.path, [IO.FileMode]::Open, [IO.FileAccess]::Read,", "[IO.File]::WriteAllText($env:SEAM_READ, '1'); $fs = [IO.File]::Open($Ticket.path, [IO.FileMode]::Open, [IO.FileAccess]::Read,"))
        r = self.ps(self.BUDGET_SEAM.replace("@@READ@@", str(self.case / "seam-read.txt")).replace("@@TMP@@", str(self.case / "seam-tmp.txt")), module=mod)
        self.assertFalse(r["read"], f"the ticket was read after the budget ended: {r}")
        self.assertEqual((r["result"], r["phase"]), ("BUSY", "cooldown"), r)

    def test_r8_rule6_no_temp_write_starts_after_the_budget_ended(self) -> None:
        mod = self.seam_text(("$tmp = $Path + '.' + [guid]::NewGuid().ToString('N') + '.tmp'", "$tmp = $Path + '.' + [guid]::NewGuid().ToString('N') + '.tmp'; Start-Sleep -Milliseconds 500"),
                             ("$fs = [IO.File]::Open($tmp, [IO.FileMode]::CreateNew,", "[IO.File]::WriteAllText($env:SEAM_TMP, '1'); $fs = [IO.File]::Open($tmp, [IO.FileMode]::CreateNew,"))
        r = self.ps(self.BUDGET_SEAM.replace("@@READ@@", str(self.case / "seam-read.txt")).replace("@@TMP@@", str(self.case / "seam-tmp.txt")), module=mod)
        self.assertFalse(r["tmp"], f"a temp file was written after the budget ended: {r}")
        self.assertEqual((r["result"], r["phase"]), ("BUSY", "cooldown"), r)

    LOCK_AFTER_BUDGET = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Phase cooldown -StaleAfterSec 600
$env:SEAM_READ = '@@READ@@'
$job = Start-Job -ArgumentList '@@MOD@@', $A.path, '@@MARK@@' -ScriptBlock { param($m, $p, $mark) Import-Module $m -Force -DisableNameChecking; $l = & (Get-Module VenueChain) { param($p) Enter-VenueTicketLock -TicketPath $p -TimeoutMs 1000 } $p; [IO.File]::WriteAllText($mark, '1'); Start-Sleep -Milliseconds 800; & (Get-Module VenueChain) { param($l) Exit-VenueTicketLock $l } $l }
$t0 = [DateTime]::UtcNow
while (-not (Test-Path -LiteralPath '@@MARK@@') -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 60) { Start-Sleep -Milliseconds 20 }
$r = Update-VenueTicket -Ticket $A -Phase 'waiting' -BudgetSec 0.1
Wait-Job $job | Out-Null; Remove-Job $job -Force
[pscustomobject]@{ result = [string]$r; read = (Test-Path -LiteralPath '@@READ@@') } | ConvertTo-Json -Compress
"""

    def test_r8_rule6_no_lock_attempt_starts_after_the_budget_ended_during_the_retry_sleep(self) -> None:
        # r8 rule 6 (r7 pass 3 A6, the lock half): the lock was released after the budget expired, during the 15 ms retry sleep, and one more attempt then took it and went on to read and write.
        mod = self.seam_text(("Start-Sleep -Milliseconds 15\n", "Start-Sleep -Milliseconds 1200\n"),
                             ("$fs = [IO.File]::Open($Ticket.path, [IO.FileMode]::Open, [IO.FileAccess]::Read,", "[IO.File]::WriteAllText($env:SEAM_READ, '1'); $fs = [IO.File]::Open($Ticket.path, [IO.FileMode]::Open, [IO.FileAccess]::Read,"))
        script = self.LOCK_AFTER_BUDGET.replace("@@MOD@@", str(mod)).replace("@@READ@@", str(self.case / "seam-read2.txt")).replace("@@MARK@@", str(self.case / "seam-lock-mark.txt"))
        r = self.ps(script, module=mod)
        self.assertFalse(r["read"], f"a lock attempt started after the budget ended and went on to read the ticket: {r}")
        self.assertEqual(r["result"], "BUSY", r)

    # ---- r9: the adversary pass on de591425 (the fix iteration: A4, A5, A7) ----

    # ---- r10 (Grok CoS G13, G14 on 2d3fda1d): the late grant, run for real ----

    LATE_GRANT_HOLDER = """
$ErrorActionPreference = 'Stop'
$cp = '@@CP@@'; $log = '@@LOG@@'
$t0 = [DateTime]::UtcNow; $hold = $null
while ($null -eq $hold -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 120) { try { $hold = [IO.File]::Open($cp, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read) } catch { Start-Sleep -Milliseconds 2 } }
if ($null -eq $hold) { [pscustomobject]@{ held = $false } | ConvertTo-Json -Compress; exit 0 }
$heldUtc = [DateTime]::UtcNow
$nonce = ''; try { $nonce = [string](Get-Content -LiteralPath $cp -Raw | ConvertFrom-Json).nonce } catch { }
$seenUtc = $null
while ($null -eq $seenUtc -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 120) {
  $txt = ''; try { $fs = [IO.File]::Open($log, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite); $sr = [IO.StreamReader]::new($fs); $txt = $sr.ReadToEnd(); $sr.Dispose() } catch { }
  if ($txt -match 'CLAIM_LATE_GRANT') { $seenUtc = [DateTime]::UtcNow } else { Start-Sleep -Milliseconds 20 }
}
$stillNamed = $false; try { $stillNamed = ([string](Get-Content -LiteralPath $cp -Raw | ConvertFrom-Json).nonce -ceq $nonce) } catch { }
$hold.Dispose()
Import-Module '@@MOD@@' -Force -DisableNameChecking
$rel = [string](Release-VenueClaim -Venue bachelor -Nonce $nonce -ClaimDir '@@D@@')
$logLines = @(Get-Content -LiteralPath $log | Where-Object { $_ -match 'CLAIM_LATE_GRANT' })
[pscustomobject]@{ held = $true; heldUtc = $heldUtc.ToString('o'); seenUtc = $(if ($seenUtc) { $seenUtc.ToString('o') } else { '' }); nonce = $nonce; stillNamed = $stillNamed; release = $rel; lines = $logLines } | ConvertTo-Json -Compress
"""

    # r11 (sol r10 blocker B2): the reader is the observer of a release already under way. It holds the claim file (FileShare.Read) from the grant, waits for the FIRST Release-VenueClaim call to be logged by the
    # seam (which does not change what the call does), lets go of the file 650 ms later, and then reports whether the claim file is still named by the batch.
    LATE_GRANT_OBSERVER = """
$ErrorActionPreference = 'Stop'
$cp = '@@CP@@'; $rl = '@@RL@@'; $closeMs = @@CLOSEMS@@
$t0 = [DateTime]::UtcNow; $hold = $null
while ($null -eq $hold -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 120) { try { $hold = [IO.File]::Open($cp, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read) } catch { Start-Sleep -Milliseconds 2 } }
if ($null -eq $hold) { [pscustomobject]@{ held = $false } | ConvertTo-Json -Compress; exit 0 }
$entry = $null
while ($null -eq $entry -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 120) { if ((Test-Path -LiteralPath $rl) -and ((Get-Item -LiteralPath $rl).Length -gt 0)) { $entry = [DateTime]::UtcNow } else { Start-Sleep -Milliseconds 2 } }
$sw = [Diagnostics.Stopwatch]::StartNew()
while ($sw.Elapsed.TotalMilliseconds -lt $closeMs) { Start-Sleep -Milliseconds 1 }
$hold.Dispose()
[pscustomobject]@{ held = $true; sawRelease = ($null -ne $entry); closedAfterMs = [int]$sw.Elapsed.TotalMilliseconds } | ConvertTo-Json -Compress
"""

    def late_grant_scenario(self, hold: bool, deadline_sec: float = 20.0, release_seam: bool = False, observe_close_ms: int = 0, slow_full_call_ms: int = 0) -> dict:
        # A real lease batch whose claim is GRANTED AFTER -DeadlineUtc: a copy of VenueChain.psm1 keeps the granted claim standing until 0.2 s past the deadline (the seam, nothing else changed), so the
        # batch takes the late-grant branch. With hold=True a reader (FileShare.Read, no Delete) holds the claim file from the grant until the batch has logged what it did, so every release is refused (BUSY).
        import shutil
        deadline = (datetime.now(timezone.utc) + timedelta(seconds=deadline_sec)).replace(microsecond=0)
        until = deadline + timedelta(milliseconds=200)
        text = MODULE.read_text(encoding="utf-8")
        anchor = "    $r = Invoke-VenueClaimAttempt @attemptArgs\n"
        self.assertEqual(text.count(anchor), 1, "late-grant seam anchor moved")
        seam = anchor + "    if ($r.granted -and $env:SEAM_UNTIL_UTC) { $u = [DateTime]::Parse($env:SEAM_UNTIL_UTC, [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::RoundtripKind); while ([DateTime]::UtcNow -lt $u) { Start-Sleep -Milliseconds 20 } }\n"
        text = text.replace(anchor, seam)
        env: dict[str, str] = {}
        rel_anchor = "    switch (Remove-VenueClaimIfUnchanged -Path $path -ExpectedNonce $Nonce -MaxAttempts $MaxAttempts) {\n"
        log_call = "[IO.File]::AppendAllText($env:SEAM_RELEASE_LOG, [DateTime]::UtcNow.ToString('o') + ' max=' + $MaxAttempts + [Environment]::NewLine)"
        if release_seam:
            # r10 adversary A1: every Release-VenueClaim call is logged with its start time and its -MaxAttempts; a full call (the default 5) takes 650 ms and answers BUSY (a release that takes most of the 750 ms
            # reserve, deterministically); r11 pass 1: the final single-open probe (-MaxAttempts 1) answers BUSY at once, so the claim is never released and the NOT_RELEASED line is what is asserted
            self.assertEqual(text.count(rel_anchor), 1, "release seam anchor moved")
            text = text.replace(rel_anchor, "    if ($env:SEAM_RELEASE_LOG) { " + log_call + "; if ($MaxAttempts -gt 1) { Start-Sleep -Milliseconds 650 }; return 'BUSY' }\n" + rel_anchor)
            env["SEAM_RELEASE_LOG"] = str(self.case / "release-calls.log")
        elif observe_close_ms:
            # r11 B2: the same log line at the start of every Release-VenueClaim call. Nothing else changed (the call runs as it ships), unless slow_full_call_ms is given (r11 pass 1 A1): then a FULL call
            # sleeps that long and answers BUSY without touching the file, and only the single-open probe runs for real
            self.assertEqual(text.count(rel_anchor), 1, "release seam anchor moved")
            slow = ("; if ($MaxAttempts -gt 1) { Start-Sleep -Milliseconds %d; return 'BUSY' }" % slow_full_call_ms) if slow_full_call_ms else ""
            text = text.replace(rel_anchor, "    if ($env:SEAM_RELEASE_LOG) { " + log_call + slow + " }\n" + rel_anchor)
            env["SEAM_RELEASE_LOG"] = str(self.case / "release-calls.log")
        runner = copy_with_siblings(LEASE_RUNNER, Path(tempfile.mkdtemp(prefix="late-", dir=self.case)))
        (runner.parent / MODULE.name).write_text(text, encoding="utf-8")
        (runner.parent.parent / "bachelor").mkdir(exist_ok=True)   # the runner reads the agent's own script at ..\\bachelor\\ultra-magnus-agent.ps1 for the liveness read-back
        shutil.copy2(DV.parent / "bachelor" / "ultra-magnus-agent.ps1", runner.parent.parent / "bachelor" / "ultra-magnus-agent.ps1")
        p = self.start_batch("L", claim_poll=1, runner=runner, deadline_utc=deadline, SEAM_UNTIL_UTC=until.strftime("%Y-%m-%dT%H:%M:%S.%fZ"), **env)
        holder = None
        if hold or observe_close_ms:
            if observe_close_ms:
                script = self.LATE_GRANT_OBSERVER.replace("@@CP@@", str(self.claim_path)).replace("@@RL@@", env["SEAM_RELEASE_LOG"]).replace("@@CLOSEMS@@", str(observe_close_ms))
            else:
                script = (self.LATE_GRANT_HOLDER.replace("@@CP@@", str(self.claim_path)).replace("@@LOG@@", str(Path(p.run_dir) / "batch.log"))   # type: ignore[attr-defined]
                          .replace("@@MOD@@", str(MODULE)).replace("@@D@@", str(self.claims)))
            f = self.case / "late-grant-holder.ps1"
            f.write_text(script, encoding="utf-8")
            holder = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(f)], capture_output=True, text=True, timeout=150)
            self.assertEqual(holder.returncode, 0, f"the claim-file holder failed:\n{holder.stdout}\n{holder.stderr}")
        p.wait(timeout=150)
        out = Path(p.out_path).read_text(encoding="utf-8", errors="replace")   # type: ignore[attr-defined]
        r = {"log": self.batch_log(p), "out": out, "deadline": deadline, "claimLeft": self.claim_path.exists(), "exit": p.returncode,
             "releaseCalls": [l for l in Path(env["SEAM_RELEASE_LOG"]).read_text(encoding="utf-8").splitlines() if l.strip()] if "SEAM_RELEASE_LOG" in env and Path(env["SEAM_RELEASE_LOG"]).exists() else []}
        if holder is not None:
            r["holder"] = json.loads([l for l in holder.stdout.splitlines() if l.strip()][-1])
            self.assertTrue(r["holder"]["held"], f"the claim file was never granted (no late grant to test):\n{r['log']}\n{out}")
        self.assertIn("CLAIM_LATE_GRANT", r["log"], f"the batch never reached its late-grant branch (the seam or the deadline is wrong):\n{r['log']}\n{out}")
        return r

    def test_r10_g14_a_late_grant_whose_release_is_refused_is_logged_not_released_and_the_claim_stays_until_it_is_freed(self) -> None:
        # r9 A7 / Grok CoS G14 (replaces r9's source-text test, which would pass with wrong logic and fail on a reformat): a REAL batch is granted the claim after -DeadlineUtc while a reader holds the
        # claim file for the whole window. Behaviour asserted: the batch logs CLAIM_LATE_GRANT_NOT_RELEASED (never "let go"), the claim still names the batch while the file is held, and the
        # release succeeds once it is freed (so the claim was never lost track of: its nonce was the grant's).
        r = self.late_grant_scenario(hold=True)
        h = r["holder"]
        self.assertTrue(any("CLAIM_LATE_GRANT_NOT_RELEASED" in l for l in h["lines"]), f"a release the reader refused was not logged as not released: {h['lines']}\n{r['log']}")
        self.assertFalse(any("CLAIM_LATE_GRANT batch=" in l for l in h["lines"]), f"a claim that was NOT let go was logged as let go (the 'CLAIM_LATE_GRANT batch=' line): {h['lines']}")
        self.assertTrue(h["stillNamed"], f"the claim did not still name the batch while the file was held: {h}")
        self.assertEqual(h["release"], "RELEASED", f"the claim could not be released once the file was freed: {h}")
        self.assertFalse(self.claim_path.exists(), "a claim was left behind after the release")

    def test_r10_g13_the_inline_release_retry_of_a_late_grant_stops_within_the_reserve(self) -> None:
        # Grok CoS G13 (r9 A7's retry): five outer tries of Release-VenueClaim (each 5 opens, 50-250 ms apart, about 0.75 s when BUSY) with a 100-500 ms sleep after each, the fifth too, ran up to about
        # 5.25 s past -DeadlineUtc. The bound is the reserve Invoke-ClaimRetryRelease uses ($script:ClaimRetryRequestReserveSec 1 s less $script:ClaimRetryRefusalTailSec 0.25 s = 0.75 s), measured from the
        # retry's start. A reader holds the claim file for the whole window; the seam makes the retry start 0.2 s past the deadline. Allowed: that 0.2 s, the 0.75 s reserve, one release call already in
        # flight when the reserve ends (about 0.75 s), and 1.3 s of tolerance for the log line and this poll = 3.0 s. The unbounded retry took 5.5 s or more.
        r = self.late_grant_scenario(hold=True)
        h = r["holder"]
        self.assertTrue(h["seenUtc"], f"no CLAIM_LATE_GRANT line was logged: {r['log']}")
        spent = (datetime.fromisoformat(h["seenUtc"].replace("Z", "+00:00")) - r["deadline"]).total_seconds()
        self.assertLess(spent, 3.0, f"the late grant's release retry ran {spent:.2f} s past -DeadlineUtc (bound: the 0.75 s reserve, one call in flight and tolerance = 3.0 s): {h['lines']}")
        self.assertTrue(any("CLAIM_LATE_GRANT_NOT_RELEASED" in l for l in h["lines"]), f"the reader held the file, so the release must be logged as not released: {h['lines']}")

    def test_r10_a1_no_release_try_starts_once_the_sleep_before_it_ran_to_the_end_of_the_reserve(self) -> None:
        # r10 adversary A1 (blocker, introduced by G13's loop): the sleep is clamped to what is left of the 0.75 s reserve, and the next try then started without asking the clock again, so a try began at the
        # reserve's end and ran a whole further release call past it. Here every release call takes 650 ms and answers BUSY (the seam): try 1 ends at about 0.65 s, the sleep is clamped to the
        # 0.1 s that is left, and the reserve is spent when it ends. Exactly ONE release call may have been made; the unfixed loop made a second.
        r = self.late_grant_scenario(hold=False, release_seam=True)
        self.assertTrue(any("CLAIM_LATE_GRANT_NOT_RELEASED" in l for l in r["log"].splitlines()), f"the always-BUSY release must be logged as not released:\n{r['log']}")
        # r11 pass 1: the final single-open probe (-MaxAttempts 1, the seam answers it BUSY at once) is not a release call and is not counted: ONE full call, and at most that one probe after it
        full = [c for c in r["releaseCalls"] if c.endswith("max=5")]
        probes = [c for c in r["releaseCalls"] if c.endswith("max=1")]
        self.assertEqual(len(full), 1, f"a release try started after the reserve was spent: calls at {r['releaseCalls']}")
        self.assertLessEqual(len(probes), 1, f"more than one final probe: {r['releaseCalls']}")
        self.assertEqual(len(full) + len(probes), len(r["releaseCalls"]), f"a call with an unexpected -MaxAttempts: {r['releaseCalls']}")

    def test_r11_pass1_a1_a_reader_that_lets_go_between_the_last_open_and_the_end_of_the_reserve_is_met_by_the_final_probe(self) -> None:
        # r11 adversary pass 1 A1 (blocker, introduced by the B2 change): with the trailing sleep gone a BUSY call answers at 500 ms, but one whose fifth open failed at 680 ms (slow opens) is followed by a 70 ms
        # sleep that spends the reserve, and no open follows it: a reader that lets go at 700 ms left the claim behind. The seam makes every FULL release call take 680 ms and answer BUSY without touching the
        # file; the observer lets go 650 ms after the first call starts (about 700 ms by the time it does). Expected: the one final single-open probe at the end of the reserve releases the claim.
        r = self.late_grant_scenario(hold=False, observe_close_ms=650, slow_full_call_ms=680)
        h = r["holder"]
        self.assertTrue(h["sawRelease"], f"the observer never saw a release call: {h}")
        lines = [l for l in r["log"].splitlines() if "CLAIM_LATE_GRANT" in l]
        self.assertTrue(any("CLAIM_LATE_GRANT batch=" in l and "let go" in l for l in lines), f"a reader that let go between the last open and the end of the reserve left the claim unreleased: {lines}\ncalls: {r['releaseCalls']}")
        self.assertFalse(r["claimLeft"], "the late grant's claim file was left behind")
        full = [c for c in r["releaseCalls"] if c.endswith("max=5")]
        self.assertEqual(len(full), 1, f"a whole release call started after the reserve was spent: {r['releaseCalls']}")
        self.assertEqual(r["exit"], 3, f"the batch must still end DEADLINE (exit 3):\n{r['log']}\n{r['out']}")
        self.assertNotRegex(r["log"], r"LEASE_OPEN|LEASE_CHARGED|LEG_START|LEG_PLAN_WRITTEN", f"a lease was opened or charged after a late grant:\n{r['log']}")

    def test_r11_b2_a_reader_that_lets_go_inside_the_reserve_does_not_leave_the_late_grants_claim_behind(self) -> None:
        # r11 sol r10 blocker B2 (introduced by r10's G13 bound): a Release-VenueClaim call's own opens fall at 0, 50, 150, 300 and 500 ms and it answers BUSY at 750 ms (a 250 ms sleep after the last open), which
        # is exactly the 0.75 s reserve, so r10 stopped after that one call. A reader that let go at 650 ms (after the last open, before the answer) left the claim file standing, which r9 would have released
        # at about 850 ms. Here the observer lets go 650 ms after the first release call starts. Expected: the claim is released and logged as let go, the batch ends DEADLINE (exit 3) with no leg
        # started (FAKE_LEG_LOG is not set, so the leg log would not exist) and no lease opened.
        r = self.late_grant_scenario(hold=False, observe_close_ms=650)
        h = r["holder"]
        self.assertTrue(h["sawRelease"], f"the observer never saw a release call: {h}")
        lines = [l for l in r["log"].splitlines() if "CLAIM_LATE_GRANT" in l]
        self.assertTrue(any("CLAIM_LATE_GRANT batch=" in l and "let go" in l for l in lines), f"a reader that let go at 650 ms left the claim unreleased (r10 gave up after one BUSY call): {lines}")
        self.assertFalse(any("NOT_RELEASED" in l for l in lines), f"the claim was logged as not released although the reader let go inside the reserve: {lines}")
        self.assertFalse(r["claimLeft"], "the late grant's claim file was left behind")
        self.assertEqual(r["exit"], 3, f"the batch must still end DEADLINE (exit 3):\n{r['log']}\n{r['out']}")
        self.assertRegex(r["log"], r"BATCH_END batch=\d+ token=\S+ reason=DEADLINE", "the batch did not end DEADLINE")
        self.assertNotRegex(r["log"], r"LEASE_OPEN|LEASE_CHARGED|LEG_START|LEG_PLAN_WRITTEN", f"a lease was opened or charged after a late grant:\n{r['log']}")

    def test_r10_g14_an_unheld_late_grant_is_let_go_and_logged_so(self) -> None:
        # the other half of the behaviour: nobody holds the claim file, the release answers at once, the claim is gone and the line says "let go"
        r = self.late_grant_scenario(hold=False)
        lines = [l for l in r["log"].splitlines() if "CLAIM_LATE_GRANT" in l]
        self.assertTrue(any("CLAIM_LATE_GRANT batch=" in l and "let go" in l for l in lines), f"a released late grant was not logged as let go: {lines}")
        self.assertFalse(any("NOT_RELEASED" in l for l in lines), f"a released late grant was logged as not released: {lines}")
        self.assertFalse(r["claimLeft"], "the late grant's claim was left behind")

    def test_r9_a4_a_phase_with_a_character_the_culture_compare_ignores_is_refused_not_stored(self) -> None:
        # r9 A4: [ValidateSet('waiting', 'cooldown')] compares with the current culture and ignores U+00AD / U+200D, so 'wait<U+00AD>ing' bound and was stored with the extra character: a ticket no ordinal reader
        # knows as ready, so a younger waiter overtook it. Both writers (New-VenueTicket, Update-VenueTicket) refuse it; the canonical spelling and a different case still store the canonical lower-case word.
        r = self.ps("""
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Phase cooldown -StaleAfterSec 600
$cases = [ordered]@{ softhyphen = ('wait' + [char]0x00AD + 'ing'); zwj = ('wait' + [char]0x200D + 'ing'); upper = 'WAITING'; mixed = 'Cooldown' }
$out = [ordered]@{}
foreach ($k in $cases.Keys) {
  $made = $null; $refused = $false
  try { $made = New-VenueTicket -Venue bachelor -RunDir ('run-' + $k) -ClaimDir $d -Phase $cases[$k] } catch { $refused = $true }
  $stored = $null; if ($made) { $stored = [string](Get-Content -LiteralPath $made.path -Raw | ConvertFrom-Json).phase }
  $out["new_$k"] = [pscustomobject]@{ refused = $refused; stored = $stored }
}
$upd = $false; try { $null = Update-VenueTicket -Ticket $A -Phase ('cool' + [char]0x00AD + 'down') } catch { $upd = $true }
$out['update_refused'] = $upd
$out['update_phase_after'] = [string](Get-Content -LiteralPath $A.path -Raw | ConvertFrom-Json).phase
$out['update_upper'] = [string](Update-VenueTicket -Ticket $A -Phase 'WAITING')
$out['update_upper_phase'] = [string](Get-Content -LiteralPath $A.path -Raw | ConvertFrom-Json).phase
$out | ConvertTo-Json -Compress -Depth 4
""")
        for k in ("softhyphen", "zwj"):
            self.assertEqual(r[f"new_{k}"], {"refused": True, "stored": None}, f"a phase with an ignored character was accepted by New-VenueTicket: {r}")
        self.assertEqual(r["new_upper"], {"refused": False, "stored": "waiting"}, r)
        self.assertEqual(r["new_mixed"], {"refused": False, "stored": "cooldown"}, r)
        self.assertTrue(r["update_refused"], f"Update-VenueTicket accepted a phase with an ignored character: {r}")
        self.assertEqual(r["update_phase_after"], "cooldown", r)
        self.assertEqual((r["update_upper"], r["update_upper_phase"]), ("OK", "waiting"), r)

    BUDGET_PATH_SEAM = """
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Phase cooldown -StaleAfterSec 600
$env:SEAM_LOCK = '@@LOCK@@'; $env:SEAM_READ = '@@READ@@'
$r = Update-VenueTicket -Ticket $A -Phase 'waiting' -BudgetSec 0.2
$phase = (Get-Content -LiteralPath $A.path -Raw | ConvertFrom-Json).phase
[pscustomobject]@{ result = [string]$r; phase = $phase; lock = (Test-Path -LiteralPath '@@LOCK@@'); read = (Test-Path -LiteralPath '@@READ@@') } | ConvertTo-Json -Compress
"""

    def test_r9_a5_no_lock_attempt_starts_after_a_slow_path_check_spent_the_budget(self) -> None:
        # r9 A5: the budget was asked at the top of an attempt, but the path check right before the lock can itself be slow on a share; the lock attempt then started past the budget.
        mod = self.seam_text(("if (-not (Test-Path -LiteralPath $Ticket.path -PathType Leaf)) { return 'LOST' }   # no lock for a ticket that is not there", "if (-not (Test-Path -LiteralPath $Ticket.path -PathType Leaf)) { return 'LOST' }; Start-Sleep -Milliseconds 400   # no lock for a ticket that is not there"),
                             ("        $lock = Enter-VenueTicketLock -TicketPath $Ticket.path", "        [IO.File]::WriteAllText($env:SEAM_LOCK, '1'); $lock = Enter-VenueTicketLock -TicketPath $Ticket.path"))
        r = self.ps(self.BUDGET_PATH_SEAM.replace("@@LOCK@@", str(self.case / "seam-a5-lock.txt")).replace("@@READ@@", str(self.case / "seam-a5-read.txt")), module=mod)
        self.assertFalse(r["lock"], f"a lock attempt started after the budget ended in the path check: {r}")
        self.assertEqual((r["result"], r["phase"]), ("BUSY", "cooldown"), r)

    def test_r9_a5_no_ticket_read_starts_after_a_slow_path_check_under_the_lock_spent_the_budget(self) -> None:
        mod = self.seam_text(("            if (-not (Test-Path -LiteralPath $Ticket.path -PathType Leaf)) { return 'LOST' }\n", "            if (-not (Test-Path -LiteralPath $Ticket.path -PathType Leaf)) { return 'LOST' }; Start-Sleep -Milliseconds 400\n"),
                             ("$fs = [IO.File]::Open($Ticket.path, [IO.FileMode]::Open, [IO.FileAccess]::Read,", "[IO.File]::WriteAllText($env:SEAM_READ, '1'); $fs = [IO.File]::Open($Ticket.path, [IO.FileMode]::Open, [IO.FileAccess]::Read,"))
        r = self.ps(self.BUDGET_PATH_SEAM.replace("@@LOCK@@", str(self.case / "seam-a5b-lock.txt")).replace("@@READ@@", str(self.case / "seam-a5b-read.txt")), module=mod)
        self.assertFalse(r["read"], f"the ticket was read after the budget ended in the path check under the lock: {r}")
        self.assertEqual((r["result"], r["phase"]), ("BUSY", "cooldown"), r)

    SEAM_A7 = """
$X = New-VenueTicket -Venue bachelor -RunDir 'run-X' -ClaimDir $d -Phase cooldown -StaleAfterSec 600 -OwnerPid @@S@@
Start-Sleep -Milliseconds 30
$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir $d -Phase cooldown -StaleAfterSec 600
Start-Sleep -Milliseconds 30
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$job = Start-Job -ArgumentList $B, $d, '@@SEAMMOD@@', '@@MARK@@' -ScriptBlock { param($B, $d, $m, $mark) $env:SEAM_MARK = $mark; Import-Module $m -Force -DisableNameChecking; Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B }
$t0 = [DateTime]::UtcNow
while (-not (Test-Path -LiteralPath '@@MARK@@') -and ([DateTime]::UtcNow - $t0).TotalSeconds -lt 60) { Start-Sleep -Milliseconds 50 }
$gone = [string](Remove-VenueTicket -Ticket $X)
$flip = Update-VenueTicket -Ticket $A -Phase 'waiting'
$r = Receive-Job $job -Wait -AutoRemoveJob
$mine = @($r.queue | Where-Object { $_.name -ceq $B.name })
[pscustomobject]@{ gone = $gone; flip = [string]$flip; state = [string]$r.state; position = [int]$r.position; queueLen = @($r.queue).Count; truePosition = $(if ($mine.Count) { [int]$mine[0].position } else { 0 }) } | ConvertTo-Json -Compress
"""

    def test_r8_rule7_the_position_of_a_given_back_claim_is_the_one_in_the_returned_queue(self) -> None:
        # r8 rule 7 (r7 pass 3 A11): the give-back returned the census made after it as the queue but the position of the snapshot before it (a runner could log 3/2).
        s = self.sleeper()
        mark = self.case / "seam-a7-mark.txt"
        mod = self.seam_module("    $r = Invoke-VenueClaimAttempt @attemptArgs\n", "    [IO.File]::WriteAllText($env:SEAM_MARK, '1'); Start-Sleep -Milliseconds 2500\n    $r = Invoke-VenueClaimAttempt @attemptArgs\n")
        r = self.ps(self.SEAM_A7.replace("@@S@@", str(s.pid)).replace("@@SEAMMOD@@", str(mod)).replace("@@MARK@@", str(mark)))
        self.assertEqual((r["gone"], r["flip"], r["state"]), ("REMOVED", "OK", "QUEUED"), r)
        self.assertEqual(r["position"], r["truePosition"], f"the position is not the caller's place in the queue it returned: {r}")
        self.assertLessEqual(r["position"], r["queueLen"], r)


if __name__ == "__main__":
    unittest.main()
