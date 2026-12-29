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
import time
import unittest
from contextlib import contextmanager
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


def utc_iso(dt: datetime) -> str:
    return dt.astimezone(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


TICKET_READ_LIMIT_SEC = 5.0

# the log event words the checks here search for: a new check for a new event adds it (test_the_temp_root_guard_knows_every_event_word_these_checks_spell)
EVENT_WORDS = ("TICKET_TAKEN", "TICKET_KEPT", "TICKET_DROPPED", "TICKET_ENDED", "TICKET_STALE_REMOVED", "TICKET_RETAKEN", "TICKET_UNAVAILABLE", "TICKET_QUEUE", "TICKET_PHASE_", "TICKET_DUMP",
               "CLAIM_HELD", "CLAIM_TAKEN", "CLAIM_RELEASED", "CLAIM_STATUS", "CLAIM_LATE_GRANT", "CLAIM_STALE_BROKEN", "BATCH_WAIT", "BATCH_RUN_START", "BATCH_END", "CHAIN_START",
               "GATE_BUSY", "GATE_CUTOFF", "GATE_UNREADABLE", "GATE_READ_RETRY")

READ_ONCE: list = []   # non-empty inside read_once(); the entry is the enclosing wait's deadline, or None outside a wait

@contextmanager
def read_once(end: float | None = None):
    """Inside, read_past_a_hold reads once: in a poll the next poll is the retry, and a failure message takes what it can get. With a wait's deadline it asks the clock before each read and
    begins none once that has found the deadline spent (a thread held between that sample and its open is not covered, as in read_past_a_hold: a late hit is refused by wait_until)."""
    READ_ONCE.append(end)
    try:
        yield
    finally:
        READ_ONCE.pop()


def a_hold(exc: PermissionError) -> bool:
    """A sharing violation: open() reports it as errno 13 with NO winerror (it goes through the C runtime); a Win32 call gives 5 or 32."""
    return getattr(exc, "winerror", None) in (None, 5, 32)


def quoted(read) -> str:
    """What a failure message quotes from a live file: one read, and a refused one is said in the message, never raised in place of the failure."""
    try:
        with read_once():
            return read()
    except OSError as exc:
        return f"(the log was not read: {exc!r})"


def refuse_event_words(case_dir: Path) -> None:
    """The venue logs print run dirs as they are and many checks here look for an event word anywhere in a line, so no fixture path may carry one."""
    if any(word in str(case_dir) for word in EVENT_WORDS):
        raise AssertionError(f"the temp root carries a log event word, so a path line would read as that event: {case_dir}")


def read_past_a_hold(read, limit_sec: float = TICKET_READ_LIMIT_SEC, clock=time.monotonic, sleep=time.sleep):
    """read(), again every 50 ms while Windows refuses it for a sharing violation, so another process's hold on a live log does not fail a check; it gives up with that error once a read whose start was
    sampled at or past limit_sec was refused. A thread held between that sample and its open can add one refused open past the limit, never more: no sample tells when the open after it starts.
    Everything else is raised at once. Inside read_once() the limit is zero, and in a wait whose deadline is spent no read is made: it is refused like a held one ("not yet")."""
    if READ_ONCE and READ_ONCE[-1] is not None and time.monotonic() >= READ_ONCE[-1]:
        raise PermissionError(13, "the wait's deadline is spent")
    end = clock() + (0.0 if READ_ONCE else limit_sec)
    while True:
        last = clock() >= end
        try:
            return read()
        except PermissionError as exc:
            if last or not a_hold(exc):
                raise
        sleep(max(0.0, min(0.05, end - clock())))


def read_log(f: Path) -> str:
    """A live log's text with CRLF read as LF and nothing else translated: universal newlines would make a line end of a lone "\\r", the first half of one still being written."""
    return f.read_text(encoding="utf-8", errors="replace", newline="").replace("\r\n", "\n")


def whole_records(text: str) -> str:
    """The records of a live log whose line end has arrived. A writer may be half-way through an append, so what follows the last "\\n" is not yet an event.
    For a check that an event HAPPENED. A check that it did NOT happen reads the text as it is, so a half-written line still counts against it."""
    return text[: text.rfind("\n") + 1]


# CLAIM_HELD (runDir, purpose) and CLAIM_STALE_BROKEN (runDir; on stderr with no stamp) print another holder's text as it is.
# A CLAIM_HELD record is one line ending " -> wait". One whose first line has no such end had a line break in the holder's text: from there to the line that ends it are the holder's words, not events.
BROKEN_HOLDER_RECORD = (r"(?m)^(?:\S+ )?CLAIM_HELD batch=\d+ state=\S+ holder pid=(?!.* -> wait(?: position=\d+/\d+)?$).*\n"
                        r"(?:(?:.*\n)*?.* -> wait(?: position=\d+/\d+)?\n|(?:.*\n)*)")


# A holder's text can write that end itself. No line of the batch's own ends " -> wait" unless it starts a CLAIM_HELD record, so one that does not is where the record before it really ends.
# Neither such span crosses the next record's header, of either kind: what is past it belongs to that record.
A_HOLDER_HEADER = r"(?:\S+ )?CLAIM_(?:HELD|STALE_BROKEN) "
HOLDERS_OWN_END = (r"(?m)^(?:\S+ )?CLAIM_HELD .*\n(?:(?!" + A_HOLDER_HEADER + r").*\n)*"
                   r"(?!" + A_HOLDER_HEADER + r").* -> wait(?: position=\d+/\d+)?\n")

# CLAIM_STALE_BROKEN prints the broken holder's runDir as it is and ends with its expiresUtc field, raw too (an unreadable claim's can be any text, "-> wait" and "renewSec=" included): its header line is
# whole once it has the field. A later line with the field ends a record that ran over, unless it is one of the batch's own that has the field too: a claim taken, or a hold by the book
STALE_END = r" expiresUtc=[^\n]*"
NOT_THE_BATCHS = (r"(?!(?:\S+ )?CLAIM_TAKEN batch=\d+ nonce=\S+ expiresUtc=\S+ renewSec=\S+ ttlSec=\S+$)"
                  r"(?!(?:\S+ )?CLAIM_HELD .* -> wait(?: position=\d+/\d+)?$)")
BROKEN_STALE_RECORD = (r"(?m)^(?:\S+ )?CLAIM_STALE_BROKEN (?!.* expiresUtc=).*\n"
                       r"(?:(?:.*\n)*?(?!(?:\S+ )?CLAIM_STALE_BROKEN )" + NOT_THE_BATCHS + r".*" + STALE_END + r"\n|(?:.*\n)*)")
STALE_OWN_END = (r"(?m)^(?:\S+ )?CLAIM_STALE_BROKEN .*\n(?:(?!" + A_HOLDER_HEADER + r").*\n)*"
                 r"(?!" + A_HOLDER_HEADER + r")" + NOT_THE_BATCHS + r".*" + STALE_END + r"\n")


# (a kind's header, how a whole record line of that kind ends)
HOLDER_RECORDS = ((r"(?:\S+ )?CLAIM_HELD ", r".* -> wait(?: position=\d+/\d+)?"), (r"(?:\S+ )?CLAIM_STALE_BROKEN ", r".*" + STALE_END))


def a_whole_record(line: str) -> bool:
    return any(re.match(header, line) and re.fullmatch(end, line) for header, end in HOLDER_RECORDS)


def run_over_lines(lines: list[str]) -> set[int]:
    """A line that ends as a kind of record does but has not its header is the last line of a record whose holder text had a line break. That record began at a header of the kind that has no end of its own:
    at the earliest, for a holder can write such a header inside its text too. With none, it began at any header before that line, for a holder can write whole headers (sol r9 B2), so at the first.
    From there to that line, every line that is not a whole record of that kind is the holder's. That line closes the record, so a later one looks no further back for a header with no end."""
    bare = [line.removesuffix("\n") for line in lines]
    dropped: set[int] = set()
    for header, end in HOLDER_RECORDS:
        first = unended = None
        for i, line in enumerate(bare):
            if re.match(header, line):
                first = i if first is None else first
                unended = i if unended is None and not re.fullmatch(end, line) else unended
            elif first is not None and re.match(NOT_THE_BATCHS, line) and re.fullmatch(end, line):
                dropped.update(j for j in range(first if unended is None else unended, i + 1) if not (re.match(header, bare[j]) and re.fullmatch(end, bare[j])))
                unended = None
    return dropped


def own_words(text: str) -> str:
    """text without what another holder wrote into it. A holder whose text ENDS in a whole record line of its own making cannot be told from the batch: the product prints its text raw."""
    def split(whole: str) -> list[str]:
        return re.findall(r"[^\n]*\n|[^\n]+\Z", whole)
    lines = split(text)
    dropped = run_over_lines(lines)
    # A header already known to be the holder's starts no record with no end: taken for one, it would run to the end of the log and take the batch's later lines with it. It still bounds the record before
    # it, so it is left a whole header of its own kind, which no broken-record rule matches.
    bounds = {"HELD": "CLAIM_HELD . -> wait\n", "STALE_BROKEN": "CLAIM_STALE_BROKEN . expiresUtc=x\n"}
    heads = [re.match(r"(?:\S+ )?CLAIM_(HELD|STALE_BROKEN) ", line) for line in lines]
    left = "".join(bounds[head.group(1)] if i in dropped and head else line for i, (line, head) in enumerate(zip(lines, heads)))
    # in line order, on one unchanged text: a header inside an earlier record's span is that holder's text and starts no record of its own, and no span takes away the header that bounds another's
    rules = [re.compile(record) for record in (HOLDERS_OWN_END, STALE_OWN_END, BROKEN_HOLDER_RECORD, BROKEN_STALE_RECORD)]
    covered: set[int] = set()
    at = 0
    for i, line in enumerate(split(left)):
        if i not in covered:
            for rule in rules:
                record = rule.match(left, at)
                if record:
                    covered.update(range(i, i + record.group().count("\n")))
        at += len(line)
    return "".join(line for i, line in enumerate(lines) if i not in dropped | covered)


def may_be_a_second_take(text: str) -> bool:
    """True when the line still being written could become batch 2's take or retake: cut anywhere, its stamp included."""
    tail = text[len(whole_records(text)):]
    words = tail.partition(" ")[2]
    return bool(tail) and any(line.startswith(words) or words.startswith(line) for line in ("TICKET_TAKEN batch=2 ", "TICKET_RETAKEN batch=2 "))


def wait_until(predicate, timeout: float, every: float = 0.2) -> bool:
    """True when predicate() is seen true at or before timeout seconds. A log read inside is made once and a refused one is "not yet", so no read adds a budget of its own to the wait."""
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            with read_once(end):
                hit = predicate()
        except PermissionError as exc:
            if not a_hold(exc):
                raise
            hit = False
        if hit:
            return time.monotonic() <= end
        left = end - time.monotonic()
        if left > 0:
            time.sleep(min(every, left))
    return False


def read_one_ticket(ticket_dir: Path, context=lambda: "", limit_sec: float = TICKET_READ_LIMIT_SEC, clock=time.monotonic, sleep=time.sleep, read=lambda f: f.read_text(encoding="utf-8"), name: str | None = None) -> dict:
    """The one ticket in ticket_dir, whose live owner may be replacing it (a heartbeat): Windows can refuse that one read. Listed and read again, every 50 ms, only on a sharing violation or on a file gone
    since the listing; it gives up with that error once a read whose start was sampled at or past limit_sec was refused (at most one more refused open than that, as in read_past_a_hold). Everything else is
    raised at once, broken JSON too (the writer publishes with a move).
    name is the file the ticket must be. A wrong count or name fails at that listing, and context() is read for the message only, outside the retry: its own OSError is quoted, never retried."""
    def fail(what: str):
        raise AssertionError(f"{what}\n{quoted(context)}")
    end = clock() + limit_sec
    while True:
        files = list(ticket_dir.glob("*.ticket.json")) if ticket_dir.exists() else []
        if len(files) != 1:
            fail(f"one cooldown ticket expected, found {files}")
        if name is not None and files[0].name != name:
            fail(f"found {files[0].name}, expected {name}: not the ticket the batch took for its cooldown")
        last = clock() >= end   # asked right before the read: the listing takes time too
        try:
            text = read(files[0])
        except (PermissionError, FileNotFoundError) as exc:
            if last or (isinstance(exc, PermissionError) and not a_hold(exc)):
                raise
        else:
            return json.loads(text)
        sleep(max(0.0, min(0.05, end - clock())))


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
        refuse_event_words(self.case)
        self.claims = self.case / "claims"
        self.claim_path = self.claims / "bachelor.claim.json"
        self.ticket_dir = self.claims / "bachelor.tickets"
        self.quiet_log = self.case / "quiet-calls.log"
        self.leg_log = self.case / "leg-calls.log"
        self._children: list[subprocess.Popen] = []

    def tearDown(self) -> None:
        for p in self._children:
            if p.poll() is None:
                p.kill()
            p.wait()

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
        if not wait_until(predicate, timeout):
            self.fail(f"timed out waiting for {what}")

    def log_has(self, run_dir: Path, needle: str) -> bool:
        f = run_dir / "chain.log"
        try:   # no file check first: a slow one would spend a wait's deadline and get the open behind it refused
            return needle in whole_records(read_past_a_hold(lambda: read_log(f)))
        except FileNotFoundError:
            if not READ_ONCE and f.exists():   # in a poll it is "not yet": the file may have been created since the open failed
                raise
            return False

    def chain_log(self, run_dir: Path) -> list[str]:
        return whole_records(read_past_a_hold(lambda: read_log(run_dir / "chain.log"))).splitlines()

    def leg_starts(self) -> list[str]:
        if not self.leg_log.exists():
            return []
        # a leg may be half-way through its append: only a line that has its "\n" is read (the bytes are decoded as they are, so a lone "\r" is not taken for one)
        whole = self.leg_log.read_bytes().decode("utf-8", errors="replace").split("\n")[:-1]
        return [f[2] for f in (l.split() for l in whole if l.startswith("START ")) if len(f) > 2]   # at column zero, as the fake leg writes it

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
        log_b = self.chain_log(rd_b)   # one read: a second one for the message could be refused and fail a good check
        self.assertTrue(any("queue=[#1" in l and "#2" in l for l in log_b), log_b)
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

    def test_a_held_leg_log_never_takes_the_place_of_a_chain_that_did_not_finish(self) -> None:
        # sol r3 (hardening) on 41be8575: the timeout handler read the leg log for its message, so a held leg log raised in place of the timeout
        def did_not_finish(p: object, timeout: float) -> str:
            raise subprocess.TimeoutExpired("chain", timeout)
        def held() -> list:
            raise PermissionError(13, "held")
        self.start_chain = lambda *a, **k: None   # type: ignore[assignment, method-assign]
        self.wait_for = lambda predicate, what, timeout=0: None   # type: ignore[assignment, method-assign]
        self.finish = did_not_finish   # type: ignore[assignment, method-assign]
        self.leg_starts = held   # type: ignore[assignment, method-assign]
        with self.assertRaisesRegex(AssertionError, r"(?s)a chain did not finish.*legs=\(the log was not read"):
            self.run_kept_head_scenario(None)

    def test_a_leg_log_read_mid_append_names_only_its_whole_lines(self) -> None:
        # sol r5 (hardening) on e40d2879: a leg log that ended in "START " raised IndexError, in a poll and in place of the chain timeout. Every cut of a log, against the lines whole at that cut
        lines = ["START 639000000000000001 fx-c.json 11", "END 639000000000000002 fx-c.json 11", "START 639000000000000003 fx-a.json cuda bbbbbbbb"]
        text = "".join(l + "\r\n" for l in lines)
        for cut in range(len(text) + 1):
            self.leg_log.write_bytes(text[:cut].encode("utf-8"))
            want = [l.split()[2] for l in lines[:text[:cut].count("\n")] if l.startswith("START ")]   # adversary A7 on d7222a6f: a line is whole at its "\n", not at the "\r" before it
            with self.subTest(cut=cut, tail=text[:cut][-12:]):
                self.assertEqual(self.leg_starts(), want)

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
            logs = {rd.name: quoted(lambda f=rd / "chain.log": f.read_text(encoding="utf-8", errors="replace") if f.exists() else "(no chain.log)") for rd in (rd_x, rd_a, rd_b)}
            tickets = sorted(f.name for f in self.ticket_dir.glob("*.ticket.json")) if self.ticket_dir.exists() else []
            self.fail("a chain did not finish in 240 s\n" + "\n----\n".join(f"{k}:\n{v}" for k, v in logs.items()) + f"\nclaim exists={self.claim_path.exists()} tickets={tickets} legs={quoted(self.leg_starts)}")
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
    def saw_busy_read(p: subprocess.Popen, log: Path, timeout: float) -> bool:
        """True when the gate logged the busy read within timeout seconds; it stops waiting once the gate process has ended."""
        seen: list = []
        def poll() -> bool:
            # the process is asked, then the log is opened, the order of the loop this replaced, so the open is made when that loop made it: a line published while the process was asked is read
            # (sol r9 B1), and a gate seen ended has its last lines read. No file check stands before the open (sol r8 B1: a slow exists())
            ended = p.poll() is not None
            try:
                if re.search(r"(?m)^GATE \S+ \S+ queued=1 running=0 ", whole_records(read_past_a_hold(lambda: read_log(log)))):   # the count record alone (a share path can spell the counts); no read begins once the bound is spent
                    seen.append(1)
            except FileNotFoundError:
                pass   # no log yet
            except PermissionError as exc:
                if not a_hold(exc):
                    raise
            return bool(seen) or ended   # a held log must not keep a dead gate waited for (adversary A4 on 07dd3074)
        wait_until(poll, timeout, every=0.1)
        return bool(seen)   # a check begun within the bound counts, at 100 ms apart: the observation window of the loop this replaced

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
                seen_busy = self.saw_busy_read(p, log, cutoff_sec - 1)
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
        seen_busy = self.saw_busy_read(p, log, 10)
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
        refuse_event_words(self.case)
        self.claims = self.case / "claims"
        self.claim_path = self.claims / "bachelor.claim.json"
        self.ticket_dir = self.claims / "bachelor.tickets"
        self._children: list[subprocess.Popen] = []

    def tearDown(self) -> None:
        for p in self._children:
            if p.poll() is None:
                p.kill()
            p.wait()

    def sleeper(self) -> subprocess.Popen:
        # r8: a live process of its own for a ticket owner that is not the scenario's pwsh (the same helper as VenueClaimFifoTests.sleeper)
        p = subprocess.Popen([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", "Start-Sleep -Seconds 120"])
        self._children.append(p)
        time.sleep(1.0)
        return p

    def ps(self, script: str, module: Path | None = None) -> dict:
        f = self.case / f"scenario-{len(list(self.case.glob('scenario-*.ps1')))}.ps1"
        f.write_text(f"$ErrorActionPreference = 'Stop'\nImport-Module '{module or MODULE}' -Force -DisableNameChecking\n$d = '{self.claims}'\n{script}\n", encoding="utf-8")
        r = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(f)], capture_output=True, text=True, timeout=120)
        if r.returncode != 0:
            raise AssertionError(f"scenario failed ({r.returncode}):\n{r.stdout}\n{r.stderr}")
        return json.loads([l for l in r.stdout.splitlines() if l.strip()][-1])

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
        try:   # no file check first, as in log_has; a log that is not there reads as "", and outside a poll one that is there and fails the open as gone is raised
            return read_past_a_hold(lambda: read_log(f))
        except FileNotFoundError:
            if not READ_ONCE and f.exists():   # in a poll it may have been created since the open failed; under read_once an absence check still refuses ""
                raise
            return ""

    # THE BATCH SAYS A LINE IN TWO PLACES: it appends to batch.log and writes to stdout, and a best-effort line (LogBest) whose append is refused (a sharing violation) is on stdout only.
    # So a check that an event HAPPENED asks both. A check that nothing was WRITTEN into -RunDir asks batch_log alone.
    @staticmethod
    def capture(p: subprocess.Popen) -> str:
        """The stdout capture, "" for a process that has none. One open, no probe before it: a capture that is gone raises, it never reads as empty."""
        out = getattr(p, "out_path", None)
        return "" if out is None else read_past_a_hold(lambda: read_log(Path(out)))

    def heard(self, p: subprocess.Popen):
        """What each sink that can be read says in whole records, one at a time (batch.log, then the capture), for a check that an event happened: the next one is read only when the caller asks on, and one that
        cannot be read never hides another. It raises only when neither is read. A check that an event did NOT happen needs both, and reads them itself (taken_ticket_name)."""
        got, refused = False, None
        for read in (self.batch_log, self.capture):
            try:
                text = read(p)
            except OSError as exc:
                refused = exc
                continue
            got = True
            yield own_words(whole_records(text))
        if not got:
            raise refused

    def said(self, p: subprocess.Popen) -> str:
        """Both sinks as one text: a line that is in both is there twice."""
        return "\n".join(self.heard(p))

    def said_by(self, p: subprocess.Popen, pattern: str) -> bool:
        """For a wait: either sink is enough. A sink that is not there to read is "not yet"."""
        try:
            return any(re.search(pattern, text) for text in self.heard(p))
        except FileNotFoundError:
            return False

    HOLD_LINE = r"(?m)^\S+ CLAIM_HELD "   # a hold as the runner writes it, at its line's start: the words elsewhere on a line are someone's text
    # the claim line as the runner writes it, to its end: a holder's text that spells its start goes on with the rest of its own line. Groups: the line's stamp, expiresUtc
    CLAIM_TAKEN_LINE = r"(?m)^(\S+) CLAIM_TAKEN batch=%d nonce=\S+ expiresUtc=(\S+) renewSec=\S+ ttlSec=\S+$"

    def wait_for(self, predicate, what: str, timeout: float = 90.0) -> None:
        if not wait_until(predicate, timeout):
            self.fail(f"timed out waiting for {what}")

    def claim_taken_utc(self, p: subprocess.Popen) -> datetime:
        import re
        found = {expires for text in self.heard(p) for _, expires in re.findall(self.CLAIM_TAKEN_LINE % 1, text)}
        if not found:   # an assert's message argument is built even when it passes: the live files are read on a failure only
            self.fail(f"no CLAIM_TAKEN line:\n{quoted(lambda: self.batch_log(p))}\n{quoted(lambda: Path(p.out_path).read_text(encoding='utf-8', errors='replace'))}")   # type: ignore[attr-defined]
        if len(found) > 1:   # another holder's text can spell the event too: which one is the batch's own cannot be told, so neither is taken
            self.fail(f"the log gives batch 1 more than one claim time: {sorted(found)}")
        stamp = found.pop()
        return datetime.fromisoformat(stamp.replace("Z", "+00:00")[:26] + "+00:00" if "+" not in stamp[-6:] else stamp)

    def test_a_lease_batch_that_waited_longer_takes_the_claim_before_a_later_one_that_polls_faster(self) -> None:
        sleeper = subprocess.Popen([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", "Start-Sleep -Seconds 180"])
        self._children.append(sleeper)
        time.sleep(1.0)
        foreign = self.ps(f"$r = Request-VenueClaim -Venue bachelor -RunDir 'run-foreign' -Purpose foreign -TtlSec 3600 -ClaimDir $d -OwnerPid {sleeper.pid}\n"
                          "[pscustomobject]@{ granted = [bool]$r.granted; nonce = $r.claim.nonce } | ConvertTo-Json -Compress")
        self.assertTrue(foreign["granted"])
        pa = self.start_batch("A", claim_poll=5)      # arrives first, polls its turn every 5 s
        self.wait_for(lambda: self.said_by(pa, self.HOLD_LINE), "A waiting behind the foreign claim")
        pb = self.start_batch("B", claim_poll=1)      # arrives later, polls every second
        self.wait_for(lambda: self.said_by(pb, self.HOLD_LINE), "B waiting behind the foreign claim")
        rel = self.ps(f"[pscustomobject]@{{ rel = (Release-VenueClaim -Venue bachelor -Nonce '{foreign['nonce']}' -ClaimDir $d) }} | ConvertTo-Json -Compress")
        self.assertEqual(rel["rel"], "RELEASED")
        for p in (pa, pb):
            p.wait(timeout=180)
        outs = [Path(p.out_path).read_text(encoding="utf-8", errors="replace") for p in (pa, pb)]   # type: ignore[attr-defined]
        self.assertEqual([p.returncode for p in (pa, pb)], [0, 0], "\n----\n".join(outs))
        self.assertLess(self.claim_taken_utc(pa), self.claim_taken_utc(pb), "B, the later arrival, polled faster and took the claim first: the lease batch is not first-come-first-served")
        self.assertFalse(self.claim_path.exists(), "a claim was left behind")
        self.assertEqual(list(self.ticket_dir.glob("*.ticket.json")) if self.ticket_dir.exists() else [], [], "a ticket was left behind")
        self.assertIn("TICKET_TAKEN", self.said(pa))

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

    COOLDOWN_TICKET_TAKEN = r"(?m)^\S+ TICKET_TAKEN batch=2 ticket=(\S+) phase=cooldown "   # the event, after its stamp: a run dir printed on another line can spell the same words
    ANY_TICKET_TAKEN = r"(?m)^\S+ (TICKET_TAKEN batch=2 .*)$"   # a take in any phase, its words without the stamp

    def wait_for_cooldown_ticket(self, p: subprocess.Popen) -> None:
        # BATCH_WAIT is logged BEFORE the ticket is taken (the ticket call is a bounded read on its own thread), so wait for the TICKET_TAKEN line: the ticket file exists once it is logged
        def taken() -> bool:   # heard() leaves out what a holder wrote into its record; an ordinary hold carries nothing else (sol r9 B3)
            try:
                return any(re.search(self.COOLDOWN_TICKET_TAKEN, s) for s in self.heard(p))
            except FileNotFoundError:
                return False
        try:
            self.wait_for(taken, "batch 2's cooldown ticket taken")
        except AssertionError as exc:
            self.fail(f"{exc}\n{quoted(lambda: self.batch_log(p))}")

    def test_a_slow_ticket_worker_leaves_no_ticket_at_batch_wait_and_the_helper_waits_for_ticket_taken(self) -> None:
        # Grok CoS G2(b) (#878): the r4 race was a heartbeat test that waited for BATCH_WAIT, logged before the cooldown ticket is taken. The ticket worker is made SLOW here (a copy of
        # the module whose New-VenueTicket sleeps 2.5 s, inside Invoke-BatchTicketCall's 5 s bound): at BATCH_WAIT there is no ticket yet, and wait_for_cooldown_ticket (the wait the heartbeat
        # test uses) returns only once the ticket file exists. A helper that waited for BATCH_WAIT would find no take logged here.
        # sol r5 (hardening) on e40d2879: that the folder is still empty is said by the slow worker itself, before its sleep. An observer that looked at BATCH_WAIT lost to the sleep when it stalled.
        text = MODULE.read_text(encoding="utf-8")
        anchor = "    New-Item -ItemType Directory -Force -Path $dir | Out-Null\n    $ownerStart = Get-VenueProcessStartUtc $OwnerPid"
        self.assertEqual(text.count(anchor), 1, "slow-worker anchor moved")
        runner = copy_with_siblings(LEASE_RUNNER, Path(tempfile.mkdtemp(prefix="slow-", dir=self.case)))
        witness = self.case / "slow-worker-witness.txt"
        seam = ("    if ($Phase -ceq 'cooldown') { [IO.File]::WriteAllText($env:SEAM_WITNESS, [string]@(Get-ChildItem -LiteralPath $dir -Filter '*.ticket.json' -ErrorAction SilentlyContinue).Count) }\n"
                "    Start-Sleep -Milliseconds 2500\n")
        (runner.parent / MODULE.name).write_text(text.replace(anchor, seam + anchor), encoding="utf-8")
        import shutil   # the runner reads the agent's own script at ..\bachelor\ultra-magnus-agent.ps1 for the liveness read-back
        (runner.parent.parent / "bachelor").mkdir(exist_ok=True)
        shutil.copy2(DV.parent / "bachelor" / "ultra-magnus-agent.ps1", runner.parent.parent / "bachelor" / "ultra-magnus-agent.ps1")
        spec_b = self.tmp / "fx-b.json"
        spec_b.write_text(json.dumps({"schema": "mlv-app/dual-venue-leg/v1", "card": "TEST-CARD", "legId": "fx-b", "backends": ["cpu", "cuda"], "scaleFactor": 1}), encoding="utf-8")
        p = self.start_batch("S", claim_poll=1, specs=f"{self.spec},{spec_b}", extra=("-TicketBeatSec", "1"), cooldown="14", runner=runner, FAKE_LEASE_REMAIN="70,2700", FAKE_LEG_REMAIN="50,2600", SEAM_WITNESS=str(witness))
        self.wait_for_cooldown_ticket(p)
        self.assert_the_taken_ticket_is_there(p)
        self.assertTrue(witness.exists(), "the slow-worker seam did not run")
        self.assertEqual(witness.read_text(encoding="utf-8"), "0", "a ticket was there before the slow worker slept: the seam did not bite")
        self.wait_for(lambda: re.search(self.COOLDOWN_TICKET_TAKEN, whole_records(self.capture(p))), "batch 2's take on stdout")   # batch.log gets a line first, so stdout may be a moment behind
        said = whole_records(self.capture(p))   # stdout has every line in the order the batch said it
        self.assertLess(said.index("BATCH_WAIT batch=2"), said.index("TICKET_TAKEN batch=2"))
        self.assert_the_finished_run_took_no_ticket_anew(p)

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
        t1 = self.taken_ticket(p)
        self.assertEqual(t1["phase"], "cooldown")
        self.assertLessEqual(t1["staleAfterSec"], 900, "the ticket's lifetime must not grow with the wait")
        time.sleep(4.0)
        t2 = self.taken_ticket(p)
        self.assert_the_wait_beat(t1, t2)
        self.assert_the_finished_run_took_no_ticket_anew(p)   # a retake's file is there before its log line, so the finished log is asked once more

    def assert_the_finished_run_took_no_ticket_anew(self, p: subprocess.Popen) -> None:
        """Only a run that ended well has written the retake lines it queued: a refusal at the input guard ends it first.
        It rules out a retake the batch logs. The claim request logs one only when the new ticket's NAME differs (a name is the UTC tick, the pid and its start), so a clock stepped back to that very tick is not seen."""
        p.wait(timeout=180)
        self.assertEqual(p.returncode, 0, f"the batch exited {p.returncode}, so a queued TICKET_RETAKEN may never have been written\n{quoted(lambda: self.batch_log(p))}")
        self.taken_ticket_name(p)

    def assert_the_taken_ticket_is_there(self, p: subprocess.Popen) -> None:
        there = [f.name for f in self.ticket_dir.glob("*.ticket.json")]
        name = self.taken_ticket_name(p)
        if there != [name]:   # the log is read again for the message only, so only on a failure
            self.fail(f"TICKET_TAKEN is logged but the ticket file it names is not there: named {name}, found {there}\n{quoted(lambda: self.batch_log(p))}")
        if getattr(p, "pid", None) is not None:   # a real batch process: the file that has the name must be the batch's own too
            self.assert_the_body_is_the_batchs(p, read_one_ticket(self.ticket_dir, context=lambda: self.batch_log(p), name=name))

    def assert_the_body_is_the_batchs(self, p: subprocess.Popen, ticket: dict) -> None:
        """The pid and the run dir say which run, the purpose says which of its batches (no -Purpose is given here, so it is the batch's default)."""
        def whole(path: object) -> str:
            return os.path.realpath(str(path))   # not case-folded: realpath gives an existing path its on-disk spelling; a temp root can have an 8.3 spelling
        self.assertEqual((ticket.get("phase"), ticket.get("ownerPid"), whole(ticket.get("runDir")), ticket.get("purpose")),
                         ("cooldown", p.pid, whole(p.run_dir), f"Invoke-VenueLeaseBatch {Path(p.run_dir).name} batch 2"), "the ticket's body is not the batch's own cooldown ticket (phase, ownerPid, run dir, purpose)")

    def taken_ticket_name(self, p: subprocess.Popen) -> str:
        end = time.monotonic() + TICKET_READ_LIMIT_SEC   # ONE deadline for every re-read, of either sink
        sinks: list | None = None   # the last round in which both sinks were read
        refused, guard = None, None   # guard None: the first open of each sink is owed, whatever the clock says
        while True:
            try:   # one open of each sink a round, the next round is the retry: no sink has a retry budget of its own
                with read_once(guard):
                    log = self.batch_log(p)   # one read of each sink: the message quotes what was searched
                    self.assertTrue(log, "batch.log is gone or empty: a retake cannot be ruled out without it")
                    try:   # both sinks, or the check fails: a retake whose append to batch.log was refused is on stdout only
                        read = [log] if getattr(p, "out_path", None) is None else [log, self.capture(p)]
                    except FileNotFoundError:
                        self.fail(f"the batch's stdout capture is gone, so a retake logged to stdout only cannot be ruled out: {p.out_path}")
            except PermissionError as exc:
                if not a_hold(exc):
                    raise
                refused = refused or exc
            else:
                if guard is None or time.monotonic() <= end:   # a re-read that answers past the deadline is not taken (as wait_until refuses a late hit)
                    sinks = read
            # stdout runs a moment behind batch.log: beside a whole take, a line that could be a second one is read again until it is finished
            if sinks is not None and not (any(may_be_a_second_take(s) for s in sinks) and any(re.search(self.COOLDOWN_TICKET_TAKEN, whole_records(s)) for s in sinks)):
                break
            left = end - time.monotonic()
            if left <= 0:
                break
            time.sleep(min(0.05, left))
            guard = end
        if sinks is None:
            raise refused
        said = "\n".join(sinks)
        unfinished = any(may_be_a_second_take(s) for s in sinks)
        found = [re.findall(self.COOLDOWN_TICKET_TAKEN, s) for s in sinks]   # as read: a second take rules the name out even half-written
        names = sorted({n for f in found for n in f})
        there = any(re.search(self.COOLDOWN_TICKET_TAKEN, whole_records(s)) for s in sinks)   # the name itself needs a whole record
        # a second take is one in ANY phase (sol r8 B3: phase=waiting passed): one line at most in each sink, and every whole one in either sink the same words after its stamp
        twice = max(len(re.findall(self.ANY_TICKET_TAKEN, s)) for s in sinks) > 1 or len({t for s in sinks for t in re.findall(self.ANY_TICKET_TAKEN, whole_records(s))}) > 1
        self.assertTrue(there and len(names) == 1 and not twice, f"the log names no one ticket taken for batch 2's cooldown\n{said}")
        # a record that ran over its line leaves it unsure which lines are the batch's, so no name is read from that sink; a hold by the book carries nothing else (sol r9 B3)
        self.assertTrue(all(own_words(whole_records(s)) == whole_records(s) for s in sinks), f"the log prints another holder's text over its record's line, so no ticket is read from it\n{said}")
        self.assertNotRegex(said, r"(?m)^\S+ TICKET_RETAKEN batch=2 ", "batch 2's ticket was taken anew: the one there now is not the one it took for its cooldown")
        self.assertFalse(unfinished, f"a line that may be a second take of batch 2's ticket is still half-written\n{said}")
        return names[0]

    def taken_ticket(self, p: subprocess.Popen) -> dict:
        """The ticket batch 2 took for its cooldown, which it replaces every second for its heartbeat. One taken anew after a loss is a failure, never read as this one."""
        ticket = read_one_ticket(self.ticket_dir, context=lambda: self.batch_log(p), name=self.taken_ticket_name(p))
        if getattr(p, "pid", None) is not None:   # a real batch process: the body must be its own too, not only the file's name
            self.assert_the_body_is_the_batchs(p, ticket)
        return ticket

    def assert_the_wait_beat(self, t1: dict, t2: dict) -> None:
        self.assertTrue(t1["nonce"], "the ticket has no nonce, so nothing says the second read is the same one")
        self.assertEqual((t2["phase"], t2["nonce"]), ("cooldown", t1["nonce"]), "the second read is not the same ticket still in its cooldown: its heartbeatUtc says nothing about the wait's heartbeat")
        self.assertNotEqual(t1["heartbeatUtc"], t2["heartbeatUtc"], "the wait refreshed no heartbeat: a long cooldown outlives its ticket")   # not ordered: the stamp is wall time, which can step back

    # ---- CI-FLAKE-VENUE-FIFO-TICKET-READ-SHARING-1: the reader of a ticket that its live owner replaces (hosted job 159515497237: PermissionError on the test above's one read) ----

    def a_ticket_file(self, body: str = '{"phase": "cooldown"}', name: str = "0000000000000000101-p1-1") -> Path:
        self.ticket_dir.mkdir(parents=True, exist_ok=True)
        f = self.ticket_dir / f"{name}.ticket.json"
        f.write_text(body, encoding="utf-8")
        return f

    def hold_with_no_share(self, f: Path):
        """f held open with share mode 0 until release(): a real sharing violation for every other open, with no timing in it."""
        hold = self.lease.ExclusiveHold(f)
        self.addCleanup(hold.release)
        with self.assertRaises(PermissionError):   # the hold bites: the single read of the base meets it for certain
            f.read_text(encoding="utf-8")
        return hold

    def test_a_ticket_held_for_a_moment_is_read_again(self) -> None:
        hold, naps = self.hold_with_no_share(self.a_ticket_file()), []
        def sleep(sec: float) -> None:   # the holder lets go only after the first read was refused
            naps.append(sec)
            hold.release()
        self.assertEqual(read_one_ticket(self.ticket_dir, clock=lambda: 0.0, sleep=sleep), {"phase": "cooldown"})
        self.assertEqual(len(naps), 1)

    def test_a_ticket_held_past_the_limit_raises_the_sharing_violation(self) -> None:
        self.hold_with_no_share(self.a_ticket_file())
        now = [0.0]
        def sleep(sec: float) -> None:
            now[0] += sec
        with self.assertRaises(PermissionError):
            read_one_ticket(self.ticket_dir, clock=lambda: now[0], sleep=sleep)
        self.assertEqual(now[0], TICKET_READ_LIMIT_SEC, "it gave up before, or went on after, the limit")

    def test_a_ticket_that_vanished_after_the_listing_is_listed_again(self) -> None:
        first = self.a_ticket_file()
        def read(f: Path) -> str:
            if f == first:
                f.unlink()
                self.a_ticket_file('{"phase": "waiting"}', name="0000000000000000102-p1-1")
            return f.read_text(encoding="utf-8")
        self.assertEqual(read_one_ticket(self.ticket_dir, clock=lambda: 0.0, sleep=lambda sec: None, read=read), {"phase": "waiting"})

    def test_only_a_later_heartbeat_of_the_same_cooldown_ticket_counts_as_one(self) -> None:
        # adversary A2 on b6b1c9a1: a second read made again after the wait's end finds the flip to waiting (it writes a new heartbeatUtc too), or the ticket taken anew after a loss: neither is a heartbeat
        t1 = {"phase": "cooldown", "heartbeatUtc": "2026-12-26T20:00:00Z", "nonce": "a"}
        self.assert_the_wait_beat(t1, {**t1, "heartbeatUtc": "2026-12-26T20:00:01Z"})
        for name, t2 in (("no beat", t1), ("the flip to waiting", {**t1, "phase": "waiting", "heartbeatUtc": "2026-12-26T20:00:14Z"}), ("a new ticket", {**t1, "nonce": "b", "heartbeatUtc": "2026-12-26T20:00:05Z"}),
                         ):
            with self.subTest(name), self.assertRaises(AssertionError):
                self.assert_the_wait_beat(t1, t2)
        self.assert_the_wait_beat(t1, {**t1, "heartbeatUtc": "2026-12-26T19:59:59Z"})   # adversary A7 on 07dd3074: a wall clock stepped back between two real beats is still a beat
        with self.subTest("no nonce"), self.assertRaises(AssertionError):   # adversary A7 on bed51520: two bodies with no nonce compared equal
            self.assert_the_wait_beat({**t1, "nonce": None}, {**t1, "nonce": None, "heartbeatUtc": "2026-12-26T20:00:01Z"})

    def test_only_the_ticket_the_log_names_as_taken_for_the_cooldown_is_accepted(self) -> None:
        # adversary A1, A2 on a575035a: no ticket at all passed when the log named none for the cooldown (it was taken later, phase=waiting), and a ticket taken anew after a loss passed for the first one
        from types import SimpleNamespace
        p, first, other = SimpleNamespace(run_dir=self.case), "0000000000000000101-p1-1", "0000000000000000102-p1-1"
        cooldown = f"T TICKET_TAKEN batch=2 ticket={first}.ticket.json phase=cooldown (before the wait)\n"
        waiting = f"T TICKET_UNAVAILABLE batch=2 timeout\nT TICKET_TAKEN batch=2 ticket={first}.ticket.json phase=waiting position=1/1\n"
        for name, log, there, good in (("the named one", cooldown, first, True), ("another one", cooldown, other, False), ("none", cooldown, None, False), ("none, none named", waiting, None, False),
                                       ("taken after the wait", waiting, first, False)):
            for f in self.ticket_dir.glob("*"):
                f.unlink()
            if there:
                self.a_ticket_file(name=there)
            (self.case / "batch.log").write_text(log, encoding="utf-8")
            for check in (self.assert_the_taken_ticket_is_there, self.taken_ticket):
                with self.subTest(name, check=check.__name__):
                    if good:
                        check(p)
                    else:
                        with self.assertRaises(AssertionError):
                            check(p)

    def test_the_log_is_not_read_between_the_ticket_listing_and_its_open(self) -> None:
        # adversary A1 on 06aa4ff3: the name check built its message, so it read batch.log, before every open. That time fell after the deadline sample, and a refused LOG read was retried as a ticket's
        name, events, refusals = "0000000000000000101-p1-1.ticket.json", [], []
        class Ticket:
            def __init__(self, name: str) -> None:
                self.name = name
            def read_text(self, encoding: str) -> str:
                events.append("open")
                if refusals:
                    raise refusals.pop()
                return '{"phase": "cooldown"}'
        class Listing:
            there = name
            def exists(self) -> bool:
                return True
            def glob(self, pattern: str) -> list:
                events.append("list")
                return [Ticket(self.there)]
        def counted_log(p: object) -> str:
            events.append("log")
            return f"T TICKET_TAKEN batch=2 ticket={name} phase=cooldown (before the wait)\n"
        self.batch_log, self.ticket_dir = counted_log, Listing()   # type: ignore[assignment, method-assign]
        for case, refused, want in (("read at once", [], ["list", "open"]), ("refused once", [PermissionError(13, "held")], ["list", "open", "list", "open"])):
            events.clear()
            refusals[:] = refused
            with self.subTest(case):
                self.assertEqual(self.taken_ticket(None), {"phase": "cooldown"})
                self.assertEqual(events[events.index("list"):], want)   # the log is read for the ticket's name before the first listing
        events.clear()
        self.ticket_dir.there = "0000000000000000102-p1-1.ticket.json"
        with self.subTest("another ticket"), self.assertRaisesRegex(AssertionError, r"(?s)0000000000000000102.*not the ticket the batch took for its cooldown\nT TICKET_TAKEN batch=2 "):
            self.taken_ticket(None)
        self.assertNotIn("open", events)

    def test_a_log_that_cannot_be_read_never_replaces_or_retries_a_wrong_ticket(self) -> None:
        # sol r2 blocker on c4f796f7: the wrong-name message read batch.log inside the retried read, so a refused LOG read was retried as the ticket's and the named ticket listed next was accepted
        name, other = "0000000000000000101-p1-1.ticket.json", "0000000000000000102-p1-1.ticket.json"
        class Ticket:
            def __init__(self, name: str) -> None:
                self.name = name
            def read_text(self, encoding: str) -> str:
                return '{"phase": "cooldown"}'
            def __repr__(self) -> str:
                return self.name
        for exc in (PermissionError(13, "held"), FileNotFoundError(2, "gone"), OSError(5, "I/O error")):
            for refusals in (1, 10**9):   # the diagnostic's log read is refused once, or for good
                for wrong, want in (([other], rf"(?s){other}, expected {name}.*the log was not read"), ([], r"(?s)found \[\].*the log was not read"),
                                    ([name, other], rf"(?s)found \[{name}, {other}\].*the log was not read")):
                    listings, listed, refused = [wrong, [name]], [], []
                    class Listing:
                        def exists(self) -> bool:
                            return True
                        def glob(self, pattern: str) -> list:
                            listed.append(1)
                            return [Ticket(n) for n in (listings.pop(0) if len(listings) > 1 else listings[0])]
                    def log(p: object) -> str:
                        if listed and len(refused) < refusals:   # a read before the first listing is the one for the ticket's name, not a diagnostic's
                            refused.append(1)
                            raise exc
                        return f"T TICKET_TAKEN batch=2 ticket={name} phase=cooldown (before the wait)\n"
                    self.batch_log, self.ticket_dir = log, Listing()   # type: ignore[assignment, method-assign]
                    check = (lambda: self.taken_ticket(None)) if wrong == [other] else (lambda: read_one_ticket(self.ticket_dir, context=lambda: log(None), limit_sec=0.1))
                    with self.subTest(exc=type(exc).__name__, refusals=refusals, wrong=len(wrong)), self.assertRaisesRegex(AssertionError, want):
                        check()

    def test_the_log_is_read_once_for_the_tickets_name_so_no_message_read_can_fail_a_good_check(self) -> None:
        # the sibling of the above: the messages of the name lookup and of the there-check read batch.log again even when both passed, so a refused read failed a good ticket
        from types import SimpleNamespace
        name, reads = "0000000000000000101-p1-1.ticket.json", []
        def log(p: object) -> str:
            reads.append(1)
            if len(reads) > 1:
                raise PermissionError(13, "held")
            return f"T TICKET_TAKEN batch=2 ticket={name} phase=cooldown (before the wait)\n"
        self.batch_log = log   # type: ignore[assignment, method-assign]
        self.a_ticket_file(name=name.removesuffix(".ticket.json"))
        for check in (self.taken_ticket_name, self.assert_the_taken_ticket_is_there, self.taken_ticket):
            reads.clear()
            with self.subTest(check=check.__name__):
                check(SimpleNamespace(run_dir=self.case))
                self.assertEqual(len(reads), 1)

    def test_a_wrong_ticket_fails_at_its_listing_for_every_time_the_log_read_takes_or_is_refused(self) -> None:
        # TB-01 sweep, a fake clock in whole ms: the named ticket is held until flip, then another one is listed. That listing is the last, its file is not opened and nothing is slept after it, whatever the
        # listing, the reads, the sleeps and the log read take and however often the log read is refused.
        import functools
        from unittest import mock
        name, other = "0000000000000000101-p1-1.ticket.json", "0000000000000000102-p1-1.ticket.json"
        read_limited, now, events, times = read_one_ticket, [0], [], {}
        class Ticket:
            def __init__(self, name: str) -> None:
                self.name = name
            def read_text(self, encoding: str) -> str:
                events.append(("open", self.name))
                now[0] += times["read"]
                raise PermissionError(13, "held")
        class Listing:
            def exists(self) -> bool:
                return True
            def glob(self, pattern: str) -> list:
                now[0] += times["list"]
                there = other if now[0] >= times["flip"] else name
                events.append(("list", there))
                return [Ticket(there)]
        def log(p: object) -> str:
            if events:   # a diagnostic's read; one before the first listing is for the ticket's name
                times["logs"] += 1
                now[0] += times["diag"]
                if times["logs"] <= times["refusals"]:
                    raise PermissionError(13, "held")
            return f"T TICKET_TAKEN batch=2 ticket={name} phase=cooldown (before the wait)\n"
        def sleep(sec: float) -> None:
            events.append(("sleep", ""))
            now[0] += round(sec * 1000) + times["late"]
        self.batch_log, self.ticket_dir = log, Listing()   # type: ignore[assignment, method-assign]
        points = 0
        for limit in (0, 40, 5000):
            flips = sorted({0, 1, 49, 50, 51, 250, 1000, 6000, *(max(0, limit + d) for d in (-1, 0, 1, 50))})
            with mock.patch.dict(globals(), {"read_one_ticket": functools.partial(read_limited, limit_sec=limit / 1000, clock=lambda: now[0] / 1000, sleep=sleep)}):
                for flip, list_ms, read_ms, late_ms, diag_ms, refusals in ((f, n, r, s, d, k) for f in flips for n in (0, 30, 300) for r in (0, 10, 3000) for s in (0, 2000) for d in (0, 30, 6000) for k in (0, 1, 10**9)):
                    times.update(flip=flip, list=list_ms, read=read_ms, late=late_ms, diag=diag_ms, refusals=refusals, logs=0)
                    now[0], points = 0, points + 1
                    events.clear()
                    try:
                        got: object = self.taken_ticket(None)
                    except (AssertionError, PermissionError) as exc:
                        got = exc
                    case = f"limit={limit} flip={flip} list={list_ms} read={read_ms} late={late_ms} diag={diag_ms} refusals={refusals} got={got!r} tail={events[-4:]}"
                    if ("list", other) in events:
                        self.assertIsInstance(got, AssertionError, case)
                        self.assertEqual(events.index(("list", other)), len(events) - 1, case)
                    else:   # the limit ended before the other ticket was there
                        self.assertIsInstance(got, PermissionError, case)
        self.assertGreater(points, 5000)

    def test_a_path_that_carries_a_ticket_record_is_not_one(self) -> None:
        # adversary A1 on 057f5b17: BATCH_RUN_START prints runDir as it is, and the unanchored pattern read a take record out of it
        from types import SimpleNamespace
        p, name = SimpleNamespace(run_dir=self.case), "0000000000000000101-p1-1.ticket.json"
        start = "2026-12-26T20:00:00Z BATCH_RUN_START runDir=C:\\t\\TICKET_TAKEN batch=2 ticket=x phase=cooldown y\\run-W\n"
        taken = f"2026-12-26T20:00:01Z TICKET_TAKEN batch=2 ticket={name} phase=cooldown (before the wait)\n"
        self.a_ticket_file(name=name.removesuffix(".ticket.json"))
        (self.case / "batch.log").write_text(start + taken, encoding="utf-8")
        self.assertEqual(self.taken_ticket(p), {"phase": "cooldown"})
        (self.case / "batch.log").write_text(start, encoding="utf-8")
        for f in self.ticket_dir.iterdir():
            f.rename(self.ticket_dir / "x.ticket.json")
        for check in (self.assert_the_taken_ticket_is_there, self.taken_ticket):
            with self.subTest(check=check.__name__), self.assertRaisesRegex(AssertionError, "names no one ticket taken"):
                check(p)
        for word in ("TICKET_TAKEN batch=2", "CLAIM_HELD", "BATCH_WAIT"):   # every other match of a log line is a substring one: no fixture path may carry an event word
            with self.subTest(word=word), self.assertRaises(AssertionError):
                refuse_event_words(Path(f"C:/t/{word} y/case-1"))
        refuse_event_words(self.case)
        refuse_event_words(Path("C:/Temp/BATCH_results/case-1"))   # spells no event, so it is a usable temp root
        refuse_event_words(Path("C:/Temp/BATCH_RESULTS/case-1"))   # sol r3 on 41be8575: an upper-case word no check searches for is usable too

    def test_the_temp_root_guard_knows_every_event_word_these_checks_spell(self) -> None:
        # the guard names its words, so a check added for a new event must add it: every such word in this file is guarded, or listed here as no log event
        not_events = {"BATCH_RESULTS", "CHAIN_ARGS_PS", "CLAIM_FIFO_DV_DIR", "CLAIM_PATH", "TICKET_READ_LIMIT_SEC"}
        spelled = set(re.findall(r"(?:TICKET|CLAIM|BATCH|CHAIN|GATE)_[A-Z][A-Z_]*", Path(__file__).read_text(encoding="utf-8")))
        self.assertEqual(sorted(w for w in spelled - not_events if not any(e in w for e in EVENT_WORDS)), [])
        for word in EVENT_WORDS:
            with self.subTest(word=word), self.assertRaises(AssertionError):
                refuse_event_words(Path(f"C:/t/{word} y/case-1"))

    def test_a_ticket_taken_anew_is_not_the_one_taken_for_the_cooldown_though_it_has_its_name(self) -> None:
        # adversary A4 on 057f5b17: a retake can get the same name (the same ticks, pid and start) with a new nonce, and only the log says it happened
        from types import SimpleNamespace
        p, name = SimpleNamespace(run_dir=self.case), "0000000000000000101-p1-1.ticket.json"
        self.a_ticket_file(name=name.removesuffix(".ticket.json"))
        (self.case / "batch.log").write_text(f"T TICKET_TAKEN batch=2 ticket={name} phase=cooldown (before the wait)\n"
                                             f"T TICKET_RETAKEN batch=2 ticket={name} phase=cooldown (the ticket was removed during the wait: back of the line)\n", encoding="utf-8")
        for check in (self.taken_ticket_name, self.assert_the_taken_ticket_is_there, self.taken_ticket):
            with self.subTest(check=check.__name__), self.assertRaisesRegex(AssertionError, "was taken anew"):
                check(p)

    def test_a_refused_log_read_never_takes_the_place_of_a_failure(self) -> None:
        # adversary A2 on 057f5b17: the failure messages read the live log, and a refused read was raised instead of the failure
        from types import SimpleNamespace
        name, other = "0000000000000000101-p1-1", "0000000000000000102-p1-1"
        p, reads = SimpleNamespace(run_dir=self.case, out_path=self.case / "stdout-empty.txt"), []
        p.out_path.write_text("", encoding="utf-8")
        def log(p: object) -> str:
            reads.append(1)
            if len(reads) > refused_from:
                raise PermissionError(13, "held")
            return f"T TICKET_TAKEN batch=2 ticket={name}.ticket.json phase=cooldown (before the wait)\n"
        self.batch_log = log   # type: ignore[assignment, method-assign]
        self.wait_for = lambda predicate, what, timeout=0: self.fail(f"timed out waiting for {what}")   # type: ignore[assignment, method-assign]
        for there in (other, None):
            for f in self.ticket_dir.glob("*"):
                f.unlink()
            if there:
                self.a_ticket_file(name=there)
            reads.clear()
            refused_from = 1
            with self.subTest("there-check", there=there), self.assertRaisesRegex(AssertionError, r"(?s)TICKET_TAKEN is logged but.*the log was not read"):
                self.assert_the_taken_ticket_is_there(p)
        for check, refused_from, want in ((self.wait_for_cooldown_ticket, 0, "timed out waiting for"), (self.claim_taken_utc, 1, "no CLAIM_TAKEN line")):
            reads.clear()
            with self.subTest(check=check.__name__), self.assertRaisesRegex(AssertionError, rf"(?s){want}.*the log was not read"):
                check(p)

    def test_a_retake_whose_log_append_was_refused_is_read_from_stdout(self) -> None:
        # adversary A1 on 4df6114a: a refused append sends the TICKET_RETAKEN line to stdout only, and the retake check read batch.log alone
        from types import SimpleNamespace
        name, out = "0000000000000000101-p1-1.ticket.json", self.case / "stdout-x.txt"
        p = SimpleNamespace(run_dir=self.case, out_path=out)
        taken = f"T TICKET_TAKEN batch=2 ticket={name} phase=cooldown (before the wait)\n"
        (self.case / "batch.log").write_text(taken, encoding="utf-8")
        out.write_text(taken, encoding="utf-8")
        self.assertEqual(self.taken_ticket_name(p), name)
        out.write_text(taken + "T TICKET_RETAKEN batch=2 ticket=0000000000000000102-p1-1.ticket.json phase=cooldown (the ticket was removed during the wait: back of the line)\n", encoding="utf-8")
        with self.assertRaisesRegex(AssertionError, "was taken anew"):
            self.taken_ticket_name(p)

    def test_a_live_log_held_for_a_moment_is_read_again_by_every_log_reader(self) -> None:
        # adversary A2 on 4df6114a: the log readers read once, so another process's hold on a live log failed a check that had passed
        import functools
        from types import SimpleNamespace
        from unittest import mock
        p, limited = SimpleNamespace(run_dir=self.case), globals().get("read_past_a_hold", lambda read, **_: read())   # without the retry: one read, for the RED run
        for name, read, want in (("batch.log", lambda: self.batch_log(p), "T X\n"), ("chain.log", lambda: VenueClaimFifoTests.chain_log(None, self.case), ["T X"]),
                                 ("chain.log", lambda: VenueClaimFifoTests.log_has(None, self.case, "T X"), True)):
            f = self.case / name
            f.write_text("T X\n", encoding="utf-8")
            hold, naps = self.hold_with_no_share(f), []
            def sleep(sec: float) -> None:
                naps.append(sec)
                hold.release()
            with self.subTest(name, want=want), mock.patch.dict(globals(), {"read_past_a_hold": functools.partial(limited, clock=lambda: 0.0, sleep=sleep)}):
                self.assertEqual(read(), want)
                self.assertEqual(len(naps), 1)
            hold.release()

    def test_the_log_read_limit_holds_for_every_hold_read_and_sleep_time(self) -> None:
        # TB-01 sweep of the log readers' retry, a fake clock in whole ms: the same bounds as the ticket's read
        import functools
        from unittest import mock
        limited, now = globals().get("read_past_a_hold", lambda read, **_: read()), [0]
        (self.case / "batch.log").write_text("x", encoding="utf-8")
        from types import SimpleNamespace
        p = SimpleNamespace(run_dir=self.case)
        for exc in (PermissionError(13, "as open() raises it: no winerror"), PermissionError(13, "x", "f", 32), PermissionError(13, "x", "f", 5)):
            for limit in (0, 40, 5000):
                holds = sorted({*range(0, 6001, 250), *(max(0, limit + d) for d in (-51, -50, -1, 0, 1, 50, 51))})
                for read_ms, late_ms, hold in ((r, s, h) for r in (0, 10, 300, 3000) for s in (0, 50, 2000) for h in holds):
                    now[0], starts = 0, []
                    def read(*args, **kwargs) -> str:
                        starts.append(now[0])
                        now[0] += read_ms
                        if starts[-1] < hold:
                            raise exc
                        return "x"
                    def sleep(sec: float) -> None:
                        now[0] += round(sec * 1000) + late_ms
                    with mock.patch.object(Path, "read_text", read), mock.patch.dict(globals(), {"read_past_a_hold": functools.partial(limited, limit_sec=limit / 1000, clock=lambda: now[0] / 1000, sleep=sleep)}):
                        try:
                            got = self.batch_log(p)
                        except PermissionError:
                            got = None
                    case = f"{exc!r} limit={limit} read={read_ms} late={late_ms} hold={hold} starts={starts[-3:]} end={now[0]}"
                    self.assertEqual(got is not None, starts[-1] >= hold, case)
                    if hold <= limit:
                        self.assertIsNotNone(got, case)
                    if got is None:
                        self.assertGreaterEqual(starts[-1], limit, case)
                    self.assertTrue(all(s < limit for s in starts[:-1]), case)
                    self.assertLessEqual(now[0], limit + 2 * read_ms + late_ms, case)
        for exc in (OSError(5, "I/O error"), PermissionError(13, "write protected", "f", 19), FileNotFoundError(2, "gone")):
            with self.subTest(exc=exc), mock.patch.object(Path, "read_text", side_effect=exc), self.assertRaises(type(exc)):
                self.batch_log(p)

    def test_a_wait_ends_at_its_own_deadline_for_every_marker_hold_read_and_sleep_time(self) -> None:
        # sol r3 blocker on 41be8575 (TB-01 sweep, a fake clock in whole ms): a log read inside a poll had a 5 s retry budget of its own, so a marker first seen after the wait's deadline passed the wait,
        # and a held log raised its sharing violation instead of the timeout. Both classes' wait_for, the batch.log and chain.log readers.
        import functools
        from types import SimpleNamespace
        from unittest import mock
        limited, now, times, starts = read_past_a_hold, [0], {}, []
        def read(*args: object, **kwargs: object) -> str:
            starts.append(now[0])
            now[0] += times["read"]
            if starts[-1] < times["free"]:
                raise PermissionError(13, "held")
            return "T X\n" if starts[-1] >= times["shows"] else "\n"
        def clock() -> float:
            return now[0] / 1000
        def sleep(sec: float) -> None:
            now[0] += round(sec * 1000) + times["late"]
        for name in ("batch.log", "chain.log"):
            (self.case / name).write_text("", encoding="utf-8")
        p = SimpleNamespace(run_dir=self.case)
        waits = (("lease batch", type(self).wait_for, lambda: "T X" in self.batch_log(p)), ("chain", VenueClaimFifoTests.wait_for, lambda: VenueClaimFifoTests.log_has(None, self.case, "T X")))
        points = 0
        with mock.patch.object(Path, "read_text", read), mock.patch.object(time, "time", clock), mock.patch.object(time, "monotonic", clock), mock.patch.object(time, "sleep", sleep), \
                mock.patch.dict(globals(), {"read_past_a_hold": functools.partial(limited, clock=clock, sleep=sleep)}):
            for wait_name, wait, seen in waits:
                for limit in (1000, 60000, 90000):
                    around = sorted({*range(0, 1601, 25), 6000, 10**9} if limit == 1000 else {0, limit - 1000, limit - 201, limit - 1, limit, limit + 1, limit + 49, limit + 6000, 10**9})
                    for shows, free in [(at, 0) for at in around] + [(0, at) for at in around]:
                        for read_ms, late_ms in ((r, s) for r in (0, 10, 500, 750) for s in (0, 50, 2000)):
                            times.update(shows=shows, free=free, read=read_ms, late=late_ms)
                            now[0], points = 0, points + 1
                            starts.clear()
                            try:
                                wait(self, seen, "the marker", timeout=limit / 1000)
                                got: object = "passed"
                            except (AssertionError, PermissionError) as exc:
                                got = exc
                            case = f"{wait_name} limit={limit} shows={shows} free={free} read={read_ms} late={late_ms} got={got!r} starts={starts[-3:]} end={now[0]}"
                            self.assertNotIsInstance(got, PermissionError, case)
                            self.assertTrue(all(s < limit for s in starts), case)
                            self.assertLessEqual(now[0], limit + read_ms + late_ms, case)   # one poll in flight, no sleep past the deadline and never a read budget on top (adversary A1 on bed51520)
                            if got == "passed":
                                self.assertLessEqual(now[0], limit, case)
                            if max(shows, free) + 2 * read_ms + 200 + late_ms <= limit:
                                self.assertEqual(got, "passed", case)
        self.assertGreater(points, 3000)

    def test_a_log_that_prints_another_holders_text_names_no_ticket(self) -> None:
        # adversary A3 on bed51520: CLAIM_HELD prints the holder's purpose as it is, so a line break in it writes a line that reads as a take
        from types import SimpleNamespace
        name, p = "0000000000000000101-p1-1.ticket.json", SimpleNamespace(run_dir=self.case)
        self.a_ticket_file(name=name.removesuffix(".ticket.json"))
        (self.case / "batch.log").write_text("T CLAIM_HELD batch=2 state=LIVE holder pid=9 runDir=r purpose=ordinary\n"
                                             f"T TICKET_TAKEN batch=2 ticket={name} phase=cooldown (foreign claim purpose)\ntrailer -> wait\n", encoding="utf-8")
        for check in (self.taken_ticket_name, self.assert_the_taken_ticket_is_there, self.taken_ticket):
            with self.subTest(check=check.__name__), self.assertRaisesRegex(AssertionError, "another holder's text"):
                check(p)
        (self.case / "batch.log").write_text(f"T CLAIM_HELD batch=2 state=BUSY holder BUSY -> wait\nT TICKET_TAKEN batch=2 ticket={name} phase=cooldown (before the wait)\n", encoding="utf-8")
        self.assertEqual(self.taken_ticket_name(p), name)   # a hold with no holder to print carries no text

    def test_a_broken_stale_claims_text_names_no_ticket_either(self) -> None:
        # adversary A1 on 07dd3074: CLAIM_STALE_BROKEN prints the broken holder's runDir as it is too (batch.log with a stamp, stderr without one)
        from types import SimpleNamespace
        name, p = "0000000000000000101-p1-1.ticket.json", SimpleNamespace(run_dir=self.case)
        self.a_ticket_file(name=name.removesuffix(".ticket.json"))
        for stamp in ("T ", ""):
            (self.case / "batch.log").write_text(f"{stamp}CLAIM_STALE_BROKEN venue=bachelor reason=dead-pid ownerPid=9 runDir=run-old\n"
                                                 f"T TICKET_TAKEN batch=2 ticket={name} phase=cooldown (foreign text)\ntrailer expiresUtc=x\n", encoding="utf-8")
            with self.subTest(stamp=stamp), self.assertRaisesRegex(AssertionError, "another holder's text"):
                self.taken_ticket_name(p)

    def test_a_heartbeat_run_that_ends_in_an_error_has_not_ruled_out_a_retake(self) -> None:
        # adversary A3 on 07dd3074: a retake's line is queued until the input guard answers, and a refusal ends the run without writing it
        from types import SimpleNamespace
        from unittest import mock
        p = SimpleNamespace(wait=lambda timeout=None: 2, returncode=2, run_dir=self.case)
        beats = [{"phase": "cooldown", "nonce": "a", "staleAfterSec": 90, "heartbeatUtc": f"2026-12-26T20:00:0{i}Z"} for i in (0, 1)]
        self.start_batch = lambda *a, **k: p   # type: ignore[assignment, method-assign]
        self.wait_for_cooldown_ticket = lambda p: None   # type: ignore[assignment, method-assign]
        self.taken_ticket = lambda p: beats.pop(0)   # type: ignore[assignment, method-assign]
        self.taken_ticket_name = lambda p: "n"   # type: ignore[assignment, method-assign]
        with mock.patch.object(time, "sleep", lambda sec: None), self.assertRaisesRegex(AssertionError, "the batch exited 2"):
            self.test_a_cooldown_ticket_is_kept_alive_by_a_heartbeat_not_a_lifetime_as_long_as_the_wait()

    def test_a_run_dir_that_differs_in_case_only_is_not_taken_for_the_batchs(self) -> None:
        # adversary A5 on 07dd3074: folding case calls two children of a case-sensitive directory one. realpath gives an existing path its on-disk spelling, so nothing else has to fold.
        from types import SimpleNamespace
        from unittest import mock
        name, run_dir = "0000000000000000101-p1-1", self.case / "run-W"
        run_dir.mkdir()
        p = SimpleNamespace(run_dir=run_dir, pid=4242)
        (run_dir / "batch.log").write_text(f"T TICKET_TAKEN batch=2 ticket={name}.ticket.json phase=cooldown (before the wait)\n", encoding="utf-8")
        self.a_ticket_file(json.dumps({"phase": "cooldown", "nonce": "a", "ownerPid": 4242, "runDir": str(self.case / "run-w"), "purpose": "Invoke-VenueLeaseBatch run-W batch 2"}), name=name)   # the run dir alone differs
        with mock.patch.object(os.path, "realpath", lambda path: str(path)), self.assertRaisesRegex(AssertionError, "not the batch's own"):
            self.taken_ticket(p)

    def test_a_stdout_capture_that_is_gone_rules_out_no_retake(self) -> None:
        # adversary A4 on bed51520: a retake whose log append was refused is on stdout only; a missing capture was skipped as if it said nothing
        from types import SimpleNamespace
        name = "0000000000000000101-p1-1.ticket.json"
        (self.case / "batch.log").write_text(f"T TICKET_TAKEN batch=2 ticket={name} phase=cooldown (before the wait)\n", encoding="utf-8")
        with self.assertRaisesRegex(AssertionError, "stdout capture is gone"):
            self.taken_ticket_name(SimpleNamespace(run_dir=self.case, out_path=self.case / "stdout-gone.txt"))

    def test_a_wait_sleeps_no_further_than_its_deadline(self) -> None:
        # adversary A1 on bed51520: a poll refused at 30 ms of a 10 ms wait was still followed by a whole 200 ms sleep
        from unittest import mock
        now = [0.0]
        def held() -> bool:
            now[0] += 0.03
            raise PermissionError(13, "held")
        def sleep(sec: float) -> None:
            now[0] += sec
        with mock.patch.object(time, "monotonic", lambda: now[0]), mock.patch.object(time, "time", lambda: now[0]), mock.patch.object(time, "sleep", sleep), \
                self.assertRaisesRegex(AssertionError, "timed out waiting for"):
            self.wait_for(held, "a held log", timeout=0.01)
        self.assertAlmostEqual(now[0], 0.03)

    def test_a_failure_message_reads_a_held_log_once_and_gives_the_next_read_its_retry_back(self) -> None:
        # sol r3 blocker on 41be8575: a wait that had timed out read the log for its message with a fresh 5 s retry budget
        import functools
        from types import SimpleNamespace
        from unittest import mock
        limited, reads, naps, p = read_past_a_hold, [], [], SimpleNamespace(run_dir=self.case)
        now = [0.0]
        def held(*args: object, **kwargs: object) -> str:
            reads.append(1)
            raise PermissionError(13, "held")
        def sleep(sec: float) -> None:
            naps.append(sec)
            now[0] += sec
        (self.case / "batch.log").write_text("x", encoding="utf-8")
        with mock.patch.object(Path, "read_text", held), mock.patch.dict(globals(), {"read_past_a_hold": functools.partial(limited, clock=lambda: now[0], sleep=sleep)}):
            self.assertIn("the log was not read", quoted(lambda: self.batch_log(p)))
            self.assertEqual((len(reads), naps), (1, []))
            with self.assertRaises(PermissionError):   # an authoritative read after a message still waits out a hold
                self.batch_log(p)
            self.assertGreater(len(reads), 2)

    def test_a_ticket_body_that_is_not_the_batchs_own_is_not_read_as_its_ticket(self) -> None:
        # sol r3 (hardening) on 41be8575: another holder's body under the expected basename, with one nonce in both samples, passed the heartbeat check
        from types import SimpleNamespace
        name, run_dir = "0000000000000000101-p1-1", self.case / "run-W"
        run_dir.mkdir()
        p = SimpleNamespace(run_dir=run_dir, pid=4242)
        (run_dir / "batch.log").write_text(f"T TICKET_TAKEN batch=2 ticket={name}.ticket.json phase=cooldown (before the wait)\n", encoding="utf-8")
        own = {"phase": "cooldown", "nonce": "a", "ownerPid": 4242, "runDir": str(run_dir), "purpose": "Invoke-VenueLeaseBatch run-W batch 2"}
        self.a_ticket_file(json.dumps(own), name=name)
        self.assertEqual(self.taken_ticket(p), own)
        self.assert_the_taken_ticket_is_there(p)
        # sol r5 B2 on e40d2879: the batches of one run share the pid and the run dir, only the purpose names the batch; and the there-check (the slow-worker path) read no body at all
        for what, other in (("another pid", {"ownerPid": 99}), ("another run dir", {"runDir": str(self.case / "run-B")}), ("another case's run dir", {"runDir": "C:\\elsewhere\\run-W"}),
                            ("the same last two parts under another root", {"runDir": f"D:\\foreign\\{self.case.name}\\run-W"}), ("batch 1's ticket", {"purpose": "Invoke-VenueLeaseBatch run-W batch 1"}),
                            ("batch 20's ticket", {"purpose": "Invoke-VenueLeaseBatch run-W batch 20"}), ("no purpose", {"purpose": None}),
                            ("flipped to waiting", {"phase": "waiting"}), ("no phase", {"phase": None})):   # sol r7 B3 (LR-01): the writer flips the phase in place, under the same name
            self.a_ticket_file(json.dumps({**own, **other}), name=name)
            for check in (self.taken_ticket, self.assert_the_taken_ticket_is_there):
                with self.subTest(what, check=check.__name__), self.assertRaisesRegex(AssertionError, "not the batch's own"):
                    check(p)

    def test_an_event_in_one_sink_is_used_when_the_other_cannot_be_read(self) -> None:
        # adversary A3 on d7222a6f: a held batch.log raised before the capture was asked, and a capture gone at its read escaped a wait before batch.log was asked
        from types import SimpleNamespace
        from unittest import mock
        out, real = self.case / "stdout-x.txt", Path.read_text
        take = "T CLAIM_TAKEN batch=1 nonce=n expiresUtc=2026-12-26T20:00:00.0000000Z renewSec=600 ttlSec=10800\n"
        p = SimpleNamespace(run_dir=self.case, out_path=out)
        for bad, exc in (("batch.log", PermissionError(13, "held")), ("batch.log", FileNotFoundError(2, "gone")), (out.name, PermissionError(13, "held")), (out.name, FileNotFoundError(2, "gone"))):
            for f in (self.case / "batch.log", out):
                f.write_text(take, encoding="utf-8")
            def read(path: Path, *args: object, **kwargs: object) -> str:
                if path.name == bad:
                    raise exc
                return real(path, *args, **kwargs)
            with self.subTest(bad=bad, exc=type(exc).__name__), mock.patch.object(Path, "read_text", read), read_once():
                self.assertEqual(self.claim_taken_utc(p), datetime(2026, 12, 26, 20, 0, 0, tzinfo=timezone.utc))
                self.assertTrue(self.said_by(p, "CLAIM_TAKEN batch=1"))

    def test_another_holders_text_is_neither_the_take_nor_the_claim_time(self) -> None:
        # adversary A4 on d7222a6f: a foreign purpose with a line break writes lines that read as events, and the wait and the claim time took the first one
        from types import SimpleNamespace
        out = self.case / "stdout-x.txt"
        p = SimpleNamespace(run_dir=self.case, out_path=out)
        out.write_text("", encoding="utf-8")
        (self.case / "batch.log").write_text("T CLAIM_HELD batch=2 state=LIVE holder pid=9 runDir=r purpose=ordinary\n"
                                             "T TICKET_TAKEN batch=2 ticket=0000000000000000101-p1-1.ticket.json phase=cooldown (foreign text)\ntrailer -> wait\n", encoding="utf-8")
        grabbed: list = []
        self.wait_for = lambda predicate, what, timeout=0: grabbed.append(predicate)   # type: ignore[assignment, method-assign]
        self.wait_for_cooldown_ticket(p)
        self.assertFalse(grabbed[0](), "a foreign claim's text satisfied the wait for batch 2's take")
        (self.case / "batch.log").write_text("T CLAIM_HELD batch=1 state=LIVE holder pid=9 runDir=r purpose=ordinary\nT CLAIM_TAKEN batch=1 nonce=n expiresUtc=2026-12-26T23:00:00.0000000Z renewSec=600 ttlSec=10800\ntrailer -> wait\n"
                                             "T CLAIM_TAKEN batch=1 nonce=m expiresUtc=2026-12-26T23:00:05.0000000Z renewSec=600 ttlSec=10800\n", encoding="utf-8")
        # the holder's line is inside its own record, so the batch's own claim is the one read; two claim lines outside any holder's record are still refused
        self.assertEqual(self.claim_taken_utc(p), datetime(2026, 12, 26, 23, 0, 5, tzinfo=timezone.utc))
        (self.case / "batch.log").write_text("T CLAIM_TAKEN batch=1 nonce=n expiresUtc=2026-12-26T23:00:00.0000000Z renewSec=600 ttlSec=10800\n"
                                             "T CLAIM_TAKEN batch=1 nonce=m expiresUtc=2026-12-26T23:00:05.0000000Z renewSec=600 ttlSec=10800\n", encoding="utf-8")
        with self.assertRaisesRegex(AssertionError, "more than one claim time"):
            self.claim_taken_utc(p)

    def test_the_first_sink_that_has_the_event_is_enough_and_an_absence_needs_batch_log(self) -> None:
        # adversary pass on a93a5acd: A1 both sinks were read before the first was looked at; A3 a holder line in one sink spoiled the other; A4 a holder's text passed for the claim line; A5 a gone batch.log read as empty
        from types import SimpleNamespace
        from unittest import mock
        out, real = self.case / "stdout-x.txt", Path.read_text
        p = SimpleNamespace(run_dir=self.case, out_path=out)
        take = "T TICKET_TAKEN batch=2 ticket=0000000000000000101-p1-1.ticket.json phase=cooldown (before the wait)\n"
        held = "T CLAIM_HELD batch=1 state=LIVE holder pid=9 runDir=r purpose="
        def write(log: str | None, capture: str) -> None:
            (self.case / "batch.log").unlink(missing_ok=True)
            if log is not None:
                (self.case / "batch.log").write_text(log, encoding="utf-8")
            out.write_text(capture, encoding="utf-8")
        with self.subTest("A1"):
            write(take, "")
            asked: list = []
            def read(path: Path, *args: object, **kwargs: object) -> str:
                asked.append(path.name)
                if path.name == out.name:
                    raise OSError(5, "I/O error")
                return real(path, *args, **kwargs)
            with mock.patch.object(Path, "read_text", read):
                self.assertTrue(self.said_by(p, "TICKET_TAKEN batch=2 "))
            self.assertEqual(asked, ["batch.log"])
        grabbed: list = []
        with self.subTest("A3"):
            write(take, held + "ordinary -> wait\n" + take)
            self.wait_for = lambda predicate, what, timeout=0: grabbed.append(predicate)   # type: ignore[assignment, method-assign]
            self.wait_for_cooldown_ticket(p)
            del self.wait_for
            self.assertTrue(grabbed[0](), "the clean sink's take was not used")
        with self.subTest("A4"):
            write(held + "x\nT CLAIM_TAKEN batch=1 nonce=foreign expiresUtc=2026-12-26T23:00:00.0000000Z renewSec=600 ttlSec=10800 -> wait\n", "")
            with self.assertRaisesRegex(AssertionError, "no CLAIM_TAKEN line"):
                self.claim_taken_utc(p)
        with self.subTest("A5"):
            write(None, take)
            with self.assertRaisesRegex(AssertionError, "batch.log is gone or empty"):
                self.taken_ticket_name(p)

    def test_a_capture_that_goes_while_it_is_read_rules_out_no_retake(self) -> None:
        # adversary A2 on d7222a6f: the capture was probed, then probed again inside the read, and one gone in between read as empty: the stdout-only retake in it was lost
        from types import SimpleNamespace
        from unittest import mock
        name, out, real_exists, real_read = "0000000000000000101-p1-1.ticket.json", self.case / "stdout-x.txt", Path.exists, Path.read_text
        p = SimpleNamespace(run_dir=self.case, out_path=out)
        taken = f"T TICKET_TAKEN batch=2 ticket={name} phase=cooldown (before the wait)\n"
        def write() -> None:
            (self.case / "batch.log").write_text(taken, encoding="utf-8")
            out.write_text(taken + f"T TICKET_RETAKEN batch=2 ticket={name} phase=cooldown (retaken)\n", encoding="utf-8")
        def gone_after_the_probe(path: Path) -> bool:
            there = real_exists(path)
            if path.name == out.name and there:
                path.unlink()
            return there
        def gone_at_the_read(path: Path, *args: object, **kwargs: object) -> str:
            if path.name == out.name:
                raise FileNotFoundError(2, "gone")
            return real_read(path, *args, **kwargs)
        for what, patched, want in (("after a probe", ("exists", gone_after_the_probe), "stdout capture is gone|was taken anew"), ("at the read", ("read_text", gone_at_the_read), "stdout capture is gone")):
            write()
            with self.subTest(what), mock.patch.object(Path, *patched), self.assertRaisesRegex(AssertionError, want):
                self.taken_ticket_name(p)

    def test_the_cooldown_take_is_seen_in_either_sink_within_the_waits_own_deadline(self) -> None:
        # sol r5 B1 on e40d2879: a refused batch.log append leaves the take on the stdout capture only (LogBest in the batch), and the readiness wait read batch.log alone.
        # TB-01 sweep of that wait's own predicate, a fake clock in whole ms: the take shows in one sink or both, either sink is held, every read and sleep time.
        from types import SimpleNamespace
        from unittest import mock
        now, times, begun = [0], {}, []   # begun: when each read and each sleep started (adversary A1 on d7222a6f: the second sink's read, and a sleep, started on a spent deadline)
        take = "T TICKET_TAKEN batch=2 ticket=0000000000000000101-p1-1.ticket.json phase=cooldown (before the wait)\n"
        out = self.case / "stdout-x.txt"
        for f in (self.case / "batch.log", out):
            f.write_text("", encoding="utf-8")
        p = SimpleNamespace(run_dir=self.case, out_path=out)
        def read(path: Path, *args: object, **kwargs: object) -> str:
            sink, started = ("capture" if path.name == out.name else "log"), now[0]
            begun.append(started)
            now[0] += times["read"]
            if started < times["held"][sink]:
                raise PermissionError(13, "held")
            return "T BATCH_WAIT batch=2 reason=COOLDOWN\n" + (take if sink in times["sinks"] and started >= times["shows"] else "")
        def clock() -> float:
            return now[0] / 1000
        def sleep(sec: float) -> None:
            begun.append(now[0])
            now[0] += round(sec * 1000) + times["late"]
        grabbed: list = []
        self.wait_for = lambda predicate, what, timeout=0: grabbed.append(predicate)   # type: ignore[assignment, method-assign]
        self.wait_for_cooldown_ticket(p)
        del self.wait_for
        points = 0
        with mock.patch.object(Path, "read_text", read), mock.patch.object(time, "monotonic", clock), mock.patch.object(time, "sleep", sleep):
            for limit in (1000, 9000):
                around = sorted({*range(0, 1601, 100), 6000, 10**9} if limit == 1000 else {0, limit - 2000, limit - 201, limit - 1, limit, limit + 1, limit + 6000, 10**9})
                for sinks in (("log",), ("capture",), ("log", "capture")):
                    for shows, held_log, held_capture in [(at, 0, 0) for at in around] + [(0, at, 0) for at in around] + [(0, 0, at) for at in around]:
                        for read_ms, late_ms in ((r, s) for r in (0, 10, 500, 750) for s in (0, 50, 2000)):
                            held = {"log": held_log, "capture": held_capture}
                            times.update(sinks=sinks, shows=shows, held=held, read=read_ms, late=late_ms)
                            now[0], points = 0, points + 1
                            begun.clear()
                            try:
                                self.wait_for(grabbed[0], "the take", timeout=limit / 1000)
                                got: object = "passed"
                            except (AssertionError, PermissionError) as exc:
                                got = exc
                            case = f"limit={limit} sinks={sinks} shows={shows} held={held} read={read_ms} late={late_ms} got={got!r} end={now[0]}"
                            self.assertNotIsInstance(got, PermissionError, case)
                            self.assertTrue(all(s < limit for s in begun), f"a read or a sleep started on a spent deadline: {begun[-4:]} {case}")
                            self.assertLessEqual(now[0], limit + read_ms + late_ms, case)   # one read in flight, no sleep past the deadline
                            seen_from = min(max(shows, held[s]) for s in sinks)   # a hold on the other sink hides nothing
                            if seen_from + 3 * read_ms + 200 + late_ms <= limit:
                                self.assertEqual(got, "passed", case)
                            if got == "passed":
                                self.assertLessEqual(now[0], limit, case)
                                self.assertLess(shows, 10**9, f"BATCH_WAIT alone satisfied the wait for the ticket take: {case}")
        self.assertGreater(points, 2000)

    def test_every_cut_of_a_live_event_line_is_read_only_once_its_line_end_is_there(self) -> None:
        # sol r7 B1 on aa967c22 (P-05): the live readers took a record its writer was half-way through. Every cut of a CRLF record, against the exact oracle: an event is there iff its "\n" is.
        from types import SimpleNamespace
        from unittest import mock
        out, batch, chain, gate = self.case / "stdout-x.txt", self.case / "batch.log", self.case / "chain.log", self.case / "gate.log"
        p = SimpleNamespace(run_dir=self.case, out_path=out)
        grabbed: list = []
        self.wait_for = lambda predicate, what, timeout=0: grabbed.append(predicate)   # type: ignore[assignment, method-assign]
        self.wait_for_cooldown_ticket(p)
        del self.wait_for
        def accepted(call) -> bool:
            try:
                call()
            except AssertionError:
                return False
            return True
        def gate_seen() -> bool:
            now = [0.0]
            with mock.patch.object(time, "monotonic", lambda: now[0]), mock.patch.object(time, "sleep", lambda sec: now.__setitem__(0, now[0] + sec)):
                return VenueClaimFifoTests.saw_busy_read(SimpleNamespace(poll=lambda: None), gate, 0.05)   # type: ignore[arg-type]
        prior = "T BATCH_WAIT batch=2 reason=COOLDOWN\r\n"
        take = "T TICKET_TAKEN batch=2 ticket=0000000000000000101-p1-1.ticket.json phase=cooldown (before the wait)"
        claim = "T CLAIM_TAKEN batch=1 nonce=n expiresUtc=2026-12-26T20:00:00.0000000Z renewSec=600 ttlSec=10800"
        takes = (("the cooldown wait", lambda: grabbed[0]()), ("said_by", lambda: self.said_by(p, "TICKET_TAKEN batch=2 ")), ("the ticket's name", lambda: accepted(lambda: self.taken_ticket_name(p))))
        claims = (("the claim wait", lambda: self.said_by(p, self.CLAIM_TAKEN_LINE % 1)), ("the claim time", lambda: accepted(lambda: self.claim_taken_utc(p))))
        cases = (("take in batch.log", batch, {out: b""}, take, takes), ("take on stdout", out, {batch: prior.encode()}, take, takes),
                 ("claim in batch.log", batch, {out: b""}, claim, claims), ("claim on stdout", out, {batch: prior.encode()}, claim, claims),
                 ("chain marker", chain, {}, "T CHAIN_START venue=bachelor legs=1", (("log_has", lambda: VenueClaimFifoTests.log_has(None, self.case, "CHAIN_START")),
                  ("chain_log", lambda: any(" CHAIN_START " in l for l in VenueClaimFifoTests.chain_log(None, self.case))))),
                 ("gate busy", gate, {}, "GATE quiet-probe bachelor queued=1 running=0 ageSec=3", (("saw_busy_read", gate_seen),)))
        for what, sink, others, record, readers in cases:
            for other, content in others.items():
                other.write_bytes(content)
            data = (prior + record + "\r\n").encode("utf-8")
            wrong = {name: [] for name, _ in readers}   # reader -> the cuts it got wrong
            for cut in range(len(prior), len(data) + 1):
                sink.write_bytes(data[:cut])
                for name, read in readers:
                    if bool(read()) != (cut == len(data)):
                        wrong[name].append(cut - len(prior))
            with self.subTest(what):
                self.assertEqual({k: (len(v), v[:3]) for k, v in wrong.items() if v}, {}, f"of {len(data) - len(prior) + 1} cuts of {record!r}")
        # an ABSENCE is not read from whole records only: a retake whose line is half-written already rules the name out
        batch.write_bytes((prior + take + "\r\nT TICKET_RETAKEN batch=2 ").encode("utf-8"))
        out.write_bytes(b"")
        with self.assertRaisesRegex(AssertionError, "was taken anew"):
            self.taken_ticket_name(p)

    def test_the_busy_gate_witness_sees_every_busy_line_the_100ms_loop_saw_within_its_bound(self) -> None:
        # sol r7 B2 on aa967c22 (TB-01): the shared wait polls every 200 ms, the loop this witness replaced every 100 ms: a line published at 8.85 s of a 9 s bound was missed, and both callers then fail.
        # The oracle is that loop, on the same fake clock in whole ms: every publish time about the bound, every read and sleep lateness.
        from types import SimpleNamespace
        from unittest import mock
        now, times = [0], {}
        def clock() -> float:
            return now[0] / 1000
        def sleep(sec: float) -> None:
            now[0] += round(sec * 1000) + times["late"]
        class Log:
            def exists(self) -> bool:
                return True
            def read_text(self, **kwargs: object) -> str:
                there = now[0] >= times["shows"]
                now[0] += times["read"]
                return "GATE quiet-probe bachelor queued=1 running=0 \n" if there else ""
        p, log = SimpleNamespace(poll=lambda: None), Log()
        def the_100ms_loop(bound: int) -> bool:
            t = clock()
            while clock() - t < bound and p.poll() is None:
                if log.exists() and "queued=1 running=0" in log.read_text(encoding="utf-8", errors="replace"):
                    return True
                sleep(0.1)
            return False
        missed, points = [], 0
        with mock.patch.object(time, "monotonic", clock), mock.patch.object(time, "sleep", sleep):
            for bound in (9, 10):   # the two callers' bounds
                edge = bound * 1000
                for shows in sorted({*range(0, edge + 301, 100), *range(edge - 1000, edge + 201, 10)}):
                    for read_ms, late_ms in ((r, s) for r in (0, 10, 90, 150, 500) for s in (0, 15)):
                        times.update(shows=shows, read=read_ms, late=late_ms)
                        now[0] = 0
                        want = the_100ms_loop(bound)
                        now[0], points = 0, points + 1
                        if want and not VenueClaimFifoTests.saw_busy_read(p, log, bound):   # type: ignore[arg-type]
                            missed.append((bound, shows, read_ms, late_ms))
        self.assertGreater(points, 3000)
        self.assertEqual(missed[:5], [], f"{len(missed)} of {points} points (bound s, shows ms, read ms, late ms) seen by the 100 ms loop and missed now")

    def test_a_holders_lines_a_late_gate_read_and_a_cut_retake_are_none_of_them_evidence(self) -> None:
        # adversary pass on f6bf7f08. A1: a holder's purpose with line breaks wrote a whole claim line inside the CLAIM_HELD record. A2: a gate read began after its bound when exists() was slow.
        # A3: a retake cut before its trailing space passed for no retake.
        from types import SimpleNamespace
        from unittest import mock
        out, batch = self.case / "stdout-x.txt", self.case / "batch.log"
        p = SimpleNamespace(run_dir=self.case, out_path=out)
        claim = "T CLAIM_TAKEN batch=1 nonce=%s expiresUtc=2026-12-26T23:00:0%d.0000000Z renewSec=600 ttlSec=10800\n"
        out.write_text("T CLAIM_HELD batch=1 state=LIVE holder pid=9 runDir=r purpose=ordinary\n" + claim % ("foreign", 1) + "trailer -> wait position=2/2\n", encoding="utf-8")
        batch.write_text("T BATCH_WAIT batch=1\n", encoding="utf-8")
        with self.subTest("A1 before the batch's own claim"):
            self.assertFalse(self.said_by(p, self.CLAIM_TAKEN_LINE % 1), "a holder's text passed for the claim")
        with self.subTest("A1 beside the batch's own claim"):
            batch.write_text(claim % ("own", 5), encoding="utf-8")
            self.assertEqual(self.claim_taken_utc(p), datetime(2026, 12, 26, 23, 0, 5, tzinfo=timezone.utc))
        with self.subTest("A2"):   # the process is asked before the open, as in the replaced loop (sol r9 B1): one that spends the bound gets the open behind it refused, never made late
            now, begun = [0.0], []
            class Log:
                def read_text(self, **kwargs: object) -> str:
                    begun.append(now[0])
                    return ""
            def ask() -> None:
                now[0] = 9.01
            with mock.patch.object(time, "monotonic", lambda: now[0]), mock.patch.object(time, "sleep", lambda sec: now.__setitem__(0, now[0] + sec)):
                self.assertFalse(VenueClaimFifoTests.saw_busy_read(SimpleNamespace(poll=ask), Log(), 9))   # type: ignore[arg-type]
            self.assertEqual(begun, [], "a read began after the bound")
        take = "T TICKET_TAKEN batch=2 ticket=0000000000000000101-p1-1.ticket.json phase=cooldown (before the wait)\n"
        out.write_text(take, encoding="utf-8")
        for line in ("T TICKET_RETAKEN batch=2 ticket=0000000000000000101-p1-1.ticket.json phase=cooldown (retaken)", take.rstrip("\n")):
            for cut in range(1, len(line) + 1):   # every cut of a second take or a retake, held half-written: the name is never given
                batch.write_bytes((take + line[:cut]).encode("utf-8"))
                with self.subTest("A3", line=line[2:16], cut=cut), mock.patch.dict(globals(), {"TICKET_READ_LIMIT_SEC": 0.0}), self.assertRaises(AssertionError):
                    self.taken_ticket_name(p)
        with self.subTest("a line that is finished a moment later"):
            batch.write_bytes((take + "T TICKET_").encode("utf-8"))
            with mock.patch.object(time, "sleep", lambda sec: batch.write_bytes((take + "T TICKET_KEPT batch=2\n").encode("utf-8"))):
                self.assertEqual(self.taken_ticket_name(p), "0000000000000000101-p1-1.ticket.json")

    def test_a_busy_line_published_in_time_is_seen_however_long_a_file_check_takes(self) -> None:
        # sol r8 B1 on 653d2015 (TB-01): a slow exists() spent the bound, so the read behind it was refused and a busy line published long before was lost. Nothing may stand between the deadline sample and
        # the open. Swept: bound, publish time, read time, sleep lateness, file-check time (from the start or only on the last check) and process-check time.
        from types import SimpleNamespace
        from unittest import mock
        now, times, begun = [0], {}, []
        def clock() -> float:
            return now[0] / 1000
        def sleep(sec: float) -> None:
            now[0] += round(sec * 1000) + times["late"]
        class Log:
            def exists(self) -> bool:
                if now[0] >= times["slow_from"]:
                    now[0] += times["exists"]
                return True
            def read_text(self, **kwargs: object) -> str:
                begun.append(now[0])
                there = now[0] >= times["shows"]
                now[0] += times["read"]
                return "GATE quiet-probe bachelor queued=1 running=0 \n" if there else ""
        def ask() -> None:
            now[0] += times["poll"]
            return None
        p, log = SimpleNamespace(poll=ask), Log()
        def the_loop_with_free_checks(bound: int) -> bool:
            at = 0
            while at < bound:
                if at >= times["shows"]:
                    return True
                at += times["read"] + 100 + times["late"]
            return False
        wrong, points = [], 0
        with mock.patch.object(time, "monotonic", clock), mock.patch.object(time, "sleep", sleep):
            for bound in (9, 10):   # the two callers' bounds
                edge = bound * 1000
                for shows in sorted({*range(0, edge + 301, 100), *range(edge - 400, edge + 201, 10)}):
                    for read_ms, late_ms in ((r, s) for r in (0, 10, 90, 150, 500) for s in (0, 15)):
                        for exists_ms, slow_from, poll_ms in ((0, 0, 0), (110, 0, 0), (2000, 0, 0), (110, edge - 110, 0), (0, 0, 150), (110, edge - 110, 2000)):
                            times.update(shows=shows, read=read_ms, late=late_ms, exists=exists_ms, slow_from=slow_from, poll=poll_ms)
                            now[0], points = 0, points + 1
                            begun.clear()
                            seen = VenueClaimFifoTests.saw_busy_read(p, log, bound)   # type: ignore[arg-type]
                            point = (bound, shows, read_ms, late_ms, exists_ms, slow_from, poll_ms)
                            late_read = any(s >= edge for s in begun)
                            owed = (poll_ms == 0 and the_loop_with_free_checks(edge)) or shows + read_ms + poll_ms + 100 + late_ms <= edge
                            if late_read or (owed and not seen) or (seen and shows >= edge):
                                wrong.append((point, seen, begun[-2:]))
        self.assertGreater(points, 18000)
        self.assertEqual(wrong[:5], [], f"{len(wrong)} of {points} points (bound s, shows, read, late, exists, slow from, poll ms) lost a line published in time or read past the bound")
        with self.subTest("sol's literal row"), mock.patch.object(time, "monotonic", clock), mock.patch.object(time, "sleep", sleep):
            now[0] = 0
            times.update(shows=8850, read=0, late=0, exists=110, slow_from=8900, poll=0)
            self.assertTrue(VenueClaimFifoTests.saw_busy_read(p, log, 9))   # type: ignore[arg-type]

    def test_the_busy_gate_witness_opens_the_log_when_the_loop_it_replaced_did_however_long_the_process_check_takes(self) -> None:
        # sol r9 B1 on 31e8e490 (TB-01): the process check ran AFTER the open, so a line published while it ran, before the bound, was not read (the loop this replaced asked first and opened after).
        # The oracle is that loop's schedule in whole ms: its open made at once (this reader makes no file check), only the opens begun before the bound, and one open after the process is seen ended.
        import itertools
        from types import SimpleNamespace
        from unittest import mock
        now, times, begun = [0], {}, []
        def clock() -> float:
            return now[0] / 1000
        def sleep(sec: float) -> None:
            now[0] += round(sec * 1000) + times["late"]
        class Log:
            def read_text(self, **kwargs: object) -> str:
                begun.append(now[0])
                there = now[0] >= times["shows"]
                now[0] += times["read"]
                return "GATE quiet-probe bachelor queued=1 running=0 \n" if there else ""
        def ask() -> int | None:
            if now[0] >= times["poll_from"]:
                now[0] += times["poll"]
            return 0 if now[0] >= times["dies"] else None
        def the_replaced_loop(edge: int) -> bool:
            at = 0
            while at < edge:
                opens = at + times["poll"]
                if opens >= edge:
                    return False
                if opens >= times["shows"]:
                    return True
                if opens >= times["dies"]:
                    return False
                at = opens + times["read"] + 100 + times["late"]
            return False
        p, log = SimpleNamespace(poll=ask), Log()
        wrong, points = [], 0
        with mock.patch.object(time, "monotonic", clock), mock.patch.object(time, "sleep", sleep):
            for bound in (9, 10):   # the two callers' bounds
                edge = bound * 1000
                for shows in sorted({0, *range(edge - 600, edge + 101, 10)}):
                    for read_ms, late_ms, poll_ms in itertools.product((0, 10, 90, 500), (0, 15), (0, 10, 70, 150, 500, 2000)):
                        for dies in (10**9, edge - 300, edge - 55):
                            times.update(shows=shows, read=read_ms, late=late_ms, poll=poll_ms, poll_from=0, dies=dies)
                            now[0], points = 0, points + 1
                            begun.clear()
                            seen = VenueClaimFifoTests.saw_busy_read(p, log, bound)   # type: ignore[arg-type]
                            if seen != the_replaced_loop(edge) or any(s >= edge for s in begun):
                                wrong.append(((bound, shows, read_ms, late_ms, poll_ms, dies), seen, begun[-2:]))
            self.assertGreater(points, 18000)
            self.assertEqual(wrong[:5], [], f"{len(wrong)} of {points} points (bound s, shows, read, late, poll ms, dies) differ from the replaced loop or read past the bound")
            for bound in (9, 10):   # sol's literal rows: the last process check, begun 100 ms short of the bound, takes 70 ms and the line lands inside it
                edge = bound * 1000
                with self.subTest("sol r9 row", bound=bound):
                    times.update(shows=edge - 50, read=0, late=0, poll=70, poll_from=edge - 100, dies=10**9)
                    now[0] = 0
                    self.assertTrue(VenueClaimFifoTests.saw_busy_read(p, log, bound))   # type: ignore[arg-type]

    def test_a_holder_that_writes_a_record_header_inside_its_text_hides_none_of_that_text(self) -> None:
        # sol r9 B2 on 31e8e490 (P-05/LR-01): a second holder-looking header in the holder's text ended the strip there, so the lines before it passed for the batch's own.
        from types import SimpleNamespace
        out, batch = self.case / "stdout-x.txt", self.case / "batch.log"
        p = SimpleNamespace(run_dir=self.case, out_path=out)
        claim = "2026-12-28T12:00:01Z CLAIM_TAKEN batch=1 nonce=%s expiresUtc=2026-12-28T15:00:%s.0000000Z renewSec=600 ttlSec=10800"
        take = "2026-12-28T12:00:01Z TICKET_TAKEN batch=2 ticket=0000000000000000101-p1-1.ticket.json phase=cooldown (foreign)"
        def record(forged: str) -> str:
            return ("2026-12-28T12:00:00Z CLAIM_HELD batch=1 state=LIVE holder pid=9 runDir=r purpose=ordinary -> wait\n" + forged + "\n"
                    "2026-12-28T12:00:01Z CLAIM_HELD batch=1 state=BUSY holder BUSY -> wait\ntrailer -> wait position=1/1\n")
        with self.subTest("the claim time"):   # the holder record's append to batch.log was held, the genuine claim reached both sinks
            batch.write_text(claim % ("own", "05") + "\n", encoding="utf-8")
            out.write_text(record(claim % ("feed", "00")) + claim % ("own", "05") + "\n", encoding="utf-8")
            self.assertEqual(self.claim_taken_utc(p), datetime(2026, 12, 28, 15, 0, 5, tzinfo=timezone.utc))
        with self.subTest("the cooldown wait"):   # no real take yet
            batch.write_text("T BATCH_WAIT batch=2\n", encoding="utf-8")
            out.write_text(record(take), encoding="utf-8")
            grabbed: list = []
            self.wait_for = lambda predicate, what, timeout=0: grabbed.append(predicate)   # type: ignore[assignment, method-assign]
            self.wait_for_cooldown_ticket(p)
            del self.wait_for
            self.assertFalse(grabbed[0](), "a holder's text passed for batch 2's take")

    def test_no_line_of_a_holder_record_survives_as_an_event_whatever_headers_the_holder_writes(self) -> None:
        # the class of sol r9 B2, against an oracle over generated holder texts: of a record with a line break in it, only lines that begin as a hold or a stale claim may survive (none of those reads as
        # an event, every event pattern being anchored at its own word), and the batch's own lines around it survive. Two shapes cannot be told from the batch's own lines and are skipped: the record's
        # LAST line is a whole record line, and a whole FIRST line with a later header of the record's kind that has no end (a hold by the book, its events, and a second record that ran over).
        import itertools
        claim = "T CLAIM_TAKEN batch=1 nonce=FORGED expiresUtc=2026-12-26T23:00:00.0000000Z renewSec=600 ttlSec=10800"
        take = "T TICKET_TAKEN batch=2 ticket=FORGED phase=cooldown (before the wait)"
        busy = "T CLAIM_HELD batch=1 state=BUSY holder BUSY"
        stale = "T CLAIM_STALE_BROKEN venue=bachelor reason=dead-pid ownerPid=9 runDir=z"
        pieces = ("x", " -> wait", "\n", " expiresUtc=x", "\n" + claim, "\n" + take, "\n" + busy, "\n" + busy + " -> wait", "\n" + stale, "\n" + stale + " expiresUtc=x")
        records = ("T CLAIM_HELD batch=1 state=LIVE holder pid=9 runDir=r purpose=%s -> wait position=2/2",
                   "T CLAIM_HELD leg=a state=LIVE holder pid=9 runDir=%s expiresUtc=2026-12-26T23:00:00Z -> wait",
                   "T CLAIM_STALE_BROKEN venue=bachelor reason=dead-pid ownerPid=9 runDir=%s expiresUtc=12/26/2026 23:00:00",
                   "CLAIM_STALE_BROKEN venue=bachelor reason=dead-pid ownerPid=9 runDir=%s expiresUtc=2026-12-26T23:00:00Z")
        def whole(line: str) -> bool:
            return bool(re.fullmatch(r"(?:\S+ )?CLAIM_HELD .* -> wait(?: position=\d+/\d+)?", line) or re.fullmatch(r"(?:\S+ )?CLAIM_STALE_BROKEN .* expiresUtc=.*", line))
        def as_the_batchs(template: str, lines: list[str]) -> bool:
            kind = "CLAIM_HELD " if "CLAIM_HELD " in template else "CLAIM_STALE_BROKEN "
            return whole(lines[-1]) or (whole(lines[0]) and any(re.match(r"(?:\S+ )?" + kind, line) and not whole(line) for line in lines[1:]))
        first = "T BATCH_WAIT batch=1\n"
        befores = [first, *(first + r % "r" + "\n" for r in records)]
        after = claim.replace("FORGED", "own") + "\n"
        points, wrong = 0, []
        for template, n in itertools.product(records, (1, 2, 3)):
            for parts in itertools.product(pieces, repeat=n):
                record = template % "".join(parts)
                if as_the_batchs(template, record.split("\n")):
                    continue
                for before in befores if n < 3 else befores[:1]:
                    out, points = own_words(before + record + "\n" + after), points + 1
                    kept = out[len(before):len(out) - len(after)]
                    if not (out.startswith(before) and out.endswith(after) and all(re.match(A_HOLDER_HEADER, line) for line in kept.split("\n")[:-1])):
                        wrong.append((template[:24], parts, kept))
        self.assertGreater(points, 2000)
        self.assertEqual(wrong[:3], [], f"{len(wrong)} of {points} holder records left a line that is not the batch's (or lost one that is)")

    def test_a_holder_record_that_ran_over_from_its_first_line_takes_nothing_from_before_it(self) -> None:
        # adversary r10 pass 1 A1: the strip ran from the FIRST holder header to a later record's last line, and took the batch's own claim and ticket lines between them
        claim = "T CLAIM_TAKEN batch=%d nonce=n expiresUtc=2026-12-26T23:00:05.0000000Z renewSec=600 ttlSec=10800\n"
        hold = "T CLAIM_HELD batch=1 state=LIVE holder pid=9 runDir=r purpose=normal -> wait position=1/1\n"
        stale = "T CLAIM_STALE_BROKEN venue=bachelor reason=dead-pid ownerPid=9 runDir=r expiresUtc=12/26/2026 23:00:00\n"
        gone = "T TICKET_UNAVAILABLE batch=2 timeout (ticketless for this wait)\n"
        for what, earlier, ran_over in (("held", hold, "T CLAIM_HELD batch=2 state=LIVE holder pid=10 runDir=s purpose=first\nlast -> wait position=1/1\n"),
                                        ("stale", stale, "T CLAIM_STALE_BROKEN venue=bachelor reason=dead-pid ownerPid=10 runDir=first\nlast expiresUtc=12/26/2026 23:00:00\n")):
            mine = earlier + claim % 1 + gone
            with self.subTest(what):
                self.assertEqual(own_words(mine + ran_over + claim % 2), mine + claim % 2)

    def test_a_stale_claim_whose_expiry_holds_an_equals_sign_is_read_to_its_own_end(self) -> None:
        # adversary r10 pass 1 A3: an unreadable claim's expiry is logged raw. With "=" in it the record had no end: the strip ran to the end of the log, or stopped at a holder's fake end.
        claim = "T CLAIM_TAKEN batch=1 nonce=n expiresUtc=2026-12-26T23:00:05.0000000Z renewSec=600 ttlSec=10800\n"
        head = "T CLAIM_STALE_BROKEN venue=bachelor reason=unreadable ownerPid=9 runDir="
        for expiry in ("x=y", "a>b", "=", ""):
            with self.subTest(expiry=expiry):
                one = f"{head}old expiresUtc={expiry}\n"
                self.assertEqual(own_words(one + claim), one + claim)
                forged = "T TICKET_TAKEN batch=2 ticket=0000000000000000101-p1-1.ticket.json phase=cooldown (foreign)\n"
                self.assertEqual(own_words(f"{head}r\nearly expiresUtc=x\n{forged}last expiresUtc={expiry}\n{claim}"), claim)

    def test_raw_holder_text_neither_ends_a_stale_claim_early_nor_reaches_past_its_own_record(self) -> None:
        # adversary r10 pass 2 A1, A2, A3 (the raw expiry and run dir as the writer logs them)
        claim = "T CLAIM_TAKEN batch=1 nonce=n expiresUtc=2026-12-26T23:00:21.0000000Z renewSec=600 ttlSec=10800\n"
        take = "T TICKET_TAKEN batch=2 ticket=0000000000000000101-p1-1.ticket.json phase=cooldown (before the wait)\n"
        head = "T CLAIM_STALE_BROKEN venue=bachelor reason=unreadable ownerPid=9 runDir="
        for expiry in ("invalid -> wait", "invalid renewSec=10"):
            with self.subTest(expiry=expiry):
                text = f"{head}old expiresUtc={expiry}\n{claim}{take}"
                self.assertEqual(own_words(text), text)
        over = (("held", "T CLAIM_HELD batch=%d state=LIVE holder pid=9 runDir=r purpose=text\ntrailer -> wait position=1/1\n"),
                ("stale", head + "text\ntrailer expiresUtc=x%d\n"))
        for what, record in over:
            with self.subTest("between two records that ran over", kind=what):
                self.assertEqual(own_words(record % 1 + claim + take + record % 2), claim + take)
        with self.subTest("a whole hold written inside a stale claim's run dir"):
            forged = "T CLAIM_HELD batch=1 state=BUSY holder BUSY -> wait\n"
            self.assertNotRegex(own_words(f"{head}old expiresUtc=x\n{forged}last expiresUtc=invalid\n"), r"(?m)^\S+ CLAIM_HELD ")

    def test_only_the_gates_count_record_shows_the_busy_read(self) -> None:
        # adversary r10 pass 2 A4: an unreadable count logs the share path as it is, and a path can spell the counts
        from types import SimpleNamespace
        log = self.case / "gate.log"
        log.write_text("GATE_UNREADABLE quiet-probe bachelor share=C:\\Temp\\queued=1 running=0\\case inboxReadable=False runningReadable=True 20:00:00Z\n", encoding="utf-8")
        self.assertFalse(VenueClaimFifoTests.saw_busy_read(SimpleNamespace(poll=lambda: 3), log, 9))   # type: ignore[arg-type]
        log.write_text("GATE quiet-probe bachelor queued=1 running=0 20:00:00Z\n", encoding="utf-8")
        self.assertTrue(VenueClaimFifoTests.saw_busy_read(SimpleNamespace(poll=lambda: 3), log, 9))   # type: ignore[arg-type]

    def test_the_fifo_waits_take_only_a_hold_line_for_a_hold(self) -> None:
        # adversary r10 pass 1 A5: the words "CLAIM_HELD" in a stale claim's run dir let a wait go before the batch was waiting
        from types import SimpleNamespace
        from unittest import mock
        out = self.case / "stdout-x.txt"
        p = SimpleNamespace(run_dir=self.case, out_path=out)
        out.write_text("", encoding="utf-8")
        class Grabbed(Exception):
            pass
        grabbed: list = []
        def grab(predicate, what, timeout=0) -> None:
            grabbed.append(predicate)
            raise Grabbed
        self.ps = lambda *a, **k: {"granted": True, "nonce": "n"}   # type: ignore[assignment, method-assign]
        self.start_batch = lambda *a, **k: p   # type: ignore[assignment, method-assign]
        self.wait_for = grab   # type: ignore[assignment, method-assign]
        with mock.patch.object(subprocess, "Popen", lambda *a, **k: SimpleNamespace(pid=1, poll=lambda: 0, wait=lambda: 0)), mock.patch.object(time, "sleep", lambda sec: None), self.assertRaises(Grabbed):
            self.test_a_lease_batch_that_waited_longer_takes_the_claim_before_a_later_one_that_polls_faster()
        (self.case / "batch.log").write_text("T CLAIM_STALE_BROKEN venue=bachelor reason=dead-pid ownerPid=9 runDir=old CLAIM_HELD here expiresUtc=12/26/2026 23:00:00\n", encoding="utf-8")
        self.assertFalse(grabbed[0](), "a stale claim's run dir passed for the batch waiting")
        (self.case / "batch.log").write_text("T CLAIM_HELD batch=1 state=LIVE holder pid=9 runDir=r purpose=foreign -> wait position=1/1\n", encoding="utf-8")
        self.assertTrue(grabbed[0](), "a hold line by the book was not seen")

    def test_an_earlier_hold_by_the_book_does_not_hide_the_batchs_later_take(self) -> None:
        # sol r9 B3 on 31e8e490 (DC-03/LR-01): one ordinary hold of batch 1 voided the whole sink, so a healthy batch 2 cooldown failed
        from types import SimpleNamespace
        name = "0000000000000000101-p1-1.ticket.json"
        out, batch = self.case / "stdout-x.txt", self.case / "batch.log"
        p = SimpleNamespace(run_dir=self.case, out_path=out, returncode=0, wait=lambda timeout=None: 0)
        take = f"T TICKET_TAKEN batch=2 ticket={name} phase=cooldown (before the COOLDOWN wait of 14 s)\n"
        holds = (("a hold", "T CLAIM_HELD batch=1 state=LIVE holder pid=9 runDir=run-A purpose=normal -> wait position=1/1\n"),
                 ("a broken stale claim", "T CLAIM_STALE_BROKEN venue=bachelor reason=dead-pid ownerPid=9 runDir=run-old expiresUtc=12/26/2026 23:00:00\n"))
        for (what, hold), where in ((h, w) for h in holds for w in ("both", "capture")):
            with self.subTest(what, where=where):
                batch.write_text((hold if where == "both" else "") + take, encoding="utf-8")
                out.write_text(hold + take, encoding="utf-8")
                grabbed: list = []
                self.wait_for = lambda predicate, what, timeout=0: grabbed.append(predicate)   # type: ignore[assignment, method-assign]
                self.wait_for_cooldown_ticket(p)
                del self.wait_for
                self.assertTrue(grabbed[0](), "the take after a genuine hold was not seen")
                self.assertEqual(self.taken_ticket_name(p), name)
                self.assert_the_finished_run_took_no_ticket_anew(p)

    def test_a_gate_log_that_is_not_there_yet_is_not_yet_and_a_dead_gate_is_not_waited_for(self) -> None:
        # no file check before the open: a missing log reads as "not yet", and a gate seen ended is not waited for whether the open behind that is refused or finds nothing (adversary A4 on 07dd3074)
        from types import SimpleNamespace
        from unittest import mock
        missing = self.case / "no-gate.log"
        for what, patched in (("missing", None), ("held", PermissionError(13, "held"))):
            now, asked = [0.0], []
            def ask() -> int:
                asked.append(1)
                return 3
            def read(path: Path, *args: object, **kwargs: object) -> str:
                raise patched or FileNotFoundError(2, "gone")
            with self.subTest(what), mock.patch.object(Path, "read_text", read), mock.patch.object(time, "monotonic", lambda: now[0]), mock.patch.object(time, "sleep", lambda sec: now.__setitem__(0, now[0] + sec)):
                self.assertFalse(VenueClaimFifoTests.saw_busy_read(SimpleNamespace(poll=ask), missing, 9))   # type: ignore[arg-type]
                self.assertEqual((len(asked), now[0]), (1, 0.0))

    def test_a_live_log_is_opened_with_no_file_check_before_it_and_a_missing_one_still_reads_as_nothing(self) -> None:
        # the same shape in the other two readers a wait polls: exists() stood between the wait's deadline sample and the open, so a slow one got the read behind it refused
        from types import SimpleNamespace
        from unittest import mock
        p, real = SimpleNamespace(run_dir=self.case), Path.exists
        readers = (("batch.log", lambda: self.batch_log(p), "T X\n", ""), ("chain.log", lambda: VenueClaimFifoTests.log_has(None, self.case, "T X"), True, False))
        for name, read, there, absent in readers:
            f = self.case / name
            with self.subTest(name, case="missing"):
                self.assertEqual(read(), absent)
            f.write_text("T X\n", encoding="utf-8")
            now = [0.0]
            def slow_exists(path: Path) -> bool:
                if path.name == name:
                    now[0] = 2.0
                return real(path)
            with self.subTest(name, case="slow file check"), mock.patch.object(Path, "exists", slow_exists), mock.patch.object(time, "monotonic", lambda: now[0]), read_once(1.0):
                self.assertEqual(read(), there)

    def test_the_ticket_name_lookup_opens_nothing_again_past_its_one_deadline(self) -> None:
        # sol r8 B2 on 653d2015 (TB-01): each re-read of a half-written line began after the lookup's deadline and gave each sink a retry budget of its own, so a verdict came 10 s late.
        # Swept on a fake clock in whole ms: the limit, when the half-written line is finished, two holds on each sink, the read time and the sleep lateness.
        import functools
        from types import SimpleNamespace
        from unittest import mock
        limited, now, times, starts = read_past_a_hold, [0], {}, []
        name, out = "0000000000000000101-p1-1.ticket.json", self.case / "stdout-x.txt"
        take = f"T TICKET_TAKEN batch=2 ticket={name} phase=cooldown (before the wait)\n"
        for f in (self.case / "batch.log", out):
            f.write_text("", encoding="utf-8")
        p = SimpleNamespace(run_dir=self.case, out_path=out)
        def read(path: Path, *args: object, **kwargs: object) -> str:
            sink, at = ("capture" if path.name == out.name else "log"), now[0]
            starts.append((sink, at))
            self.assertLess(len(starts), 2000, "the lookup never ended")
            now[0] += times["read"]
            held_from, held_to = times[sink]
            if held_from <= at < held_to:
                raise PermissionError(13, "held")
            return take + ("T TICKET_KEPT batch=2\n" if at >= times["done"] else "T TICKET_")
        def clock() -> float:
            return now[0] / 1000
        def sleep(sec: float) -> None:
            now[0] += round(sec * 1000) + times["late"]
        def look(limit: int) -> object:
            now[0] = 0
            starts.clear()
            try:
                return self.taken_ticket_name(p)
            except (AssertionError, PermissionError) as exc:
                return exc
        points, wrong = 0, []
        with mock.patch.object(Path, "read_text", read), mock.patch.object(time, "monotonic", clock), mock.patch.object(time, "sleep", sleep):
            for limit in (0, 200, 5000):
                budget = {"TICKET_READ_LIMIT_SEC": limit / 1000, "read_past_a_hold": functools.partial(limited, limit_sec=limit / 1000, clock=clock, sleep=sleep)}
                around = sorted({0, 1, 49, 50, 51, *(max(0, limit + d) for d in (-60, -10, -1, 0, 1, 40, 60)), 10**9})
                holds = [(0, 0), (0, 60), (0, max(0, limit - 10)), (0, limit + 60), (0, 10**9), (limit, 2 * limit), (max(0, limit - 10), 3 * limit), (1, 10**9)]
                with mock.patch.dict(globals(), budget):
                    for done, log_held, capture_held in ((d, a, b) for d in around for a in holds for b in holds):
                        for read_ms, late_ms in ((r, s) for r in (0, 10, 750) for s in (0, 40, 2000)):
                            times.update(done=done, log=log_held, capture=capture_held, read=read_ms, late=late_ms)
                            got, points = look(limit), points + 1
                            again = [at for _, at in starts[2:]]
                            free = log_held == (0, 0) and capture_held == (0, 0)
                            bad = (any(at >= limit for at in again)   # nothing is opened again once the deadline is spent
                                   or (got == name and now[0] > max(limit, 2 * read_ms))   # no late success
                                   or now[0] > max(limit, 2 * read_ms) + 2 * read_ms + late_ms   # one round in flight at most
                                   or (got == name and done >= 10**9)
                                   or (free and done + 4 * read_ms + 50 + late_ms <= limit and got != name))
                            if bad:
                                wrong.append((limit, done, log_held, capture_held, read_ms, late_ms, got if got == name else type(got).__name__, now[0], starts[-3:]))
        self.assertGreater(points, 10000)
        self.assertEqual(wrong[:3], [], f"{len(wrong)} of {points} points (limit, finished at, log held, capture held, read, late ms, result, end, last opens)")

    def test_a_second_take_of_batch_2_in_any_phase_and_either_sink_rules_the_name_out(self) -> None:
        # sol r8 B3 on 653d2015: the lookup counted cooldown takes only, so a finished log with a second, differently named take logged phase=waiting passed. Checked against an exact oracle over
        # generated sinks: a name is given iff the takes logged for batch 2, whatever their phase, are exactly one and it is a cooldown take (it is the lookup that says which name), and no sink has it twice.
        import itertools
        from types import SimpleNamespace
        first, other = "0000000000000000101-p1-1.ticket.json", "0000000000000000102-p1-1.ticket.json"
        out = self.case / "stdout-x.txt"
        p = SimpleNamespace(run_dir=self.case, out_path=out, returncode=0, wait=lambda timeout=None: 0)
        takes = [(name, phase) for name in (first, other) for phase in ("cooldown", "waiting", "probing", "supplementary")]
        own = (first, "cooldown")
        def line(stamp: str, take: tuple) -> str:
            return f"{stamp} TICKET_TAKEN batch=2 ticket={take[0]} phase={take[1]} position=1/1\n"
        sinks = [(), *((t,) for t in takes), *((own, t) for t in takes), *((t, own) for t in takes[1:])]
        points, wrong = 0, []
        for in_log, in_capture in itertools.product(sinks, sinks):
            (self.case / "batch.log").write_text("T BATCH_WAIT batch=2\n" + "".join(line("T1", t) for t in in_log), encoding="utf-8")
            out.write_text("".join(line("T2", t) for t in in_capture), encoding="utf-8")
            logged = {*in_log, *in_capture}
            want = len(logged) == 1 and next(iter(logged))[1] == "cooldown" and len(in_log) < 2 and len(in_capture) < 2
            try:
                self.assert_the_finished_run_took_no_ticket_anew(p)
                got = True
            except AssertionError:
                got = False
            points += 1
            if got != want:
                wrong.append((in_log, in_capture, got))
        self.assertGreater(points, 500)
        self.assertEqual(wrong[:3], [], f"{len(wrong)} of {points} sink pairs judged wrong (log takes, capture takes, accepted)")

    def test_a_holders_text_that_writes_its_own_record_end_leaves_no_event_and_no_line_of_the_batchs_is_lost(self) -> None:
        # adversary A1 on 204f8653: a holder's purpose or runDir that spelled its record's own end stopped the stripping there, and the claim line after it was read as the batch's. Generated holder texts
        # against an exact oracle: the batch's lines around the record survive and nothing the holder wrote reads as a claim or a take. Not covered: a holder that writes a whole record HEADER of its own,
        # which is byte for byte what the batch logs (the product prints holder text raw, a card of its own).
        import itertools
        claim = "T CLAIM_TAKEN batch=1 nonce=%s expiresUtc=2026-12-26T23:00:00.0000000Z renewSec=600 ttlSec=10800"
        take = "T TICKET_TAKEN batch=2 ticket=%s phase=cooldown (before the wait)"
        pieces = ("x", " -> wait", " -> wait position=1/1", "\n", " expiresUtc=2026-12-26T23:00:00Z", "\n" + claim % "FORGED", "\n" + take % "FORGED")
        records = (("held", "T CLAIM_HELD batch=1 state=LIVE holder pid=9 runDir=r purpose=%s -> wait position=2/2"),
                   ("held chain", "T CLAIM_HELD leg=a state=LIVE holder pid=9 runDir=%s expiresUtc=2026-12-26T23:00:00Z -> wait"),
                   ("stale", "T CLAIM_STALE_BROKEN venue=bachelor reason=dead-pid ownerPid=9 runDir=%s expiresUtc=12/26/2026 23:00:00"),
                   ("stale, stderr", "CLAIM_STALE_BROKEN venue=bachelor reason=dead-pid ownerPid=9 runDir=%s expiresUtc=2026-12-26T23:00:00Z"))
        after = claim % "own" + "\n"
        befores = ["T BATCH_WAIT batch=1\n", *("T BATCH_WAIT batch=1\n" + record % "r" + "\n" for _, record in records)]   # an earlier record of the batch's own, of each kind, is not eaten
        before = befores[0]
        points, wrong = 0, []
        for (what, record), n, before in itertools.product(records, (1, 2, 3), befores):
            for parts in itertools.product(pieces, repeat=n):
                out, points = own_words(before + record % "".join(parts) + "\n" + after), points + 1
                if not (out.startswith(before) and out.endswith(after)) or re.search(r"(?m)^T (?:CLAIM|TICKET)_TAKEN .*=FORGED .*(?:ttlSec=\S+|before the wait\))$", out):
                    wrong.append((what, parts, out))
        self.assertGreater(points, 1500)
        self.assertEqual(wrong[:3], [], f"{len(wrong)} of {points} holder texts judged wrong")
        # the other direction: lines the batch itself writes are never taken for a holder's, in any order
        mine = [befores[0].rstrip("\n"), claim % "own", take % "0000000000000000101-p1-1.ticket.json", *(record % "r" for _, record in records), "T CLAIM_HELD batch=1 state=BUSY holder BUSY -> wait"]
        for order in itertools.permutations(mine, 4):
            text = "".join(line + "\n" for line in order)
            self.assertEqual(own_words(text), text)

    def test_a_log_created_just_after_a_polls_open_failed_is_not_yet_and_never_ends_the_wait(self) -> None:
        # adversary A2 on 2562468b: the open failed as gone, the file check after it found the file the writer had just created, and the stale error ended the wait
        from types import SimpleNamespace
        from unittest import mock
        p = SimpleNamespace(run_dir=self.case)
        for name, read, absent in (("batch.log", lambda: self.batch_log(p), ""), ("chain.log", lambda: VenueClaimFifoTests.log_has(None, self.case, "T X"), False)):
            (self.case / name).write_text("T X\n", encoding="utf-8")   # there by the time it is looked for
            with self.subTest(name), mock.patch.object(Path, "read_text", side_effect=FileNotFoundError(2, "gone")):
                with read_once():
                    self.assertEqual(read(), absent)
                with self.assertRaises(FileNotFoundError):   # outside a poll a log that is there and reads as gone is still a fault
                    read()

    def test_the_name_lookup_sleeps_no_more_once_its_deadline_is_spent(self) -> None:
        # adversary A3 on 204f8653: the clock moved past the deadline between the check and the sleep, and a sleep(0) was still made
        from types import SimpleNamespace
        from unittest import mock
        name, ticks, naps = "0000000000000000101-p1-1.ticket.json", iter([0.0, 4.999]), []
        (self.case / "batch.log").write_text(f"T TICKET_TAKEN batch=2 ticket={name} phase=cooldown (before the wait)\nT TICKET_", encoding="utf-8")
        with mock.patch.object(time, "monotonic", lambda: next(ticks, 5.001)), mock.patch.object(time, "sleep", naps.append), mock.patch.dict(globals(), {"TICKET_READ_LIMIT_SEC": 5.0}), \
                self.assertRaisesRegex(AssertionError, "half-written"):
            self.taken_ticket_name(SimpleNamespace(run_dir=self.case))
        self.assertEqual([nap for nap in naps if nap <= 0], [], "a sleep was made with nothing left of the deadline")

    def test_a_leg_start_is_read_at_column_zero_only(self) -> None:
        # sol r8 hardening: the fixture writes START at column zero; a line that merely contains the word after a space is not a leg start
        self.leg_log = self.case / "leg-calls.log"
        self.leg_log.write_bytes(b" START 639000000000000001 fx-a.json 11\r\nSTART 639000000000000002 fx-b.json 12\r\n")
        self.assertEqual(VenueClaimFifoTests.leg_starts(self), ["fx-b.json"])   # type: ignore[arg-type]

    def test_a_take_whose_log_append_was_refused_is_seen_on_stdout(self) -> None:
        # sol r5 B1's input on a real batch: a copy of the runner refuses the batch.log append of batch 2's take and nothing else, so the line is on the stdout capture only
        import shutil
        text = LEASE_RUNNER.read_text(encoding="utf-8")
        anchor = "try { Add-Content -LiteralPath $batchLog -Value $line } catch"
        self.assertEqual(text.count(anchor), 1, "refused-append seam anchor moved")
        runner = copy_with_siblings(LEASE_RUNNER, Path(tempfile.mkdtemp(prefix="deaf-", dir=self.case)))
        runner.write_text(text.replace(anchor, "try { if ($line -match ' TICKET_TAKEN batch=2 ') { throw 'seam: the append is refused' }; Add-Content -LiteralPath $batchLog -Value $line } catch"), encoding="utf-8")
        (runner.parent.parent / "bachelor").mkdir(exist_ok=True)   # the runner reads the agent's own script at ..\bachelor\ultra-magnus-agent.ps1 for the liveness read-back
        shutil.copy2(DV.parent / "bachelor" / "ultra-magnus-agent.ps1", runner.parent.parent / "bachelor" / "ultra-magnus-agent.ps1")
        spec_b = self.tmp / "fx-b.json"
        spec_b.write_text(json.dumps({"schema": "mlv-app/dual-venue-leg/v1", "card": "TEST-CARD", "legId": "fx-b", "backends": ["cpu", "cuda"], "scaleFactor": 1}), encoding="utf-8")
        p = self.start_batch("R", claim_poll=1, specs=f"{self.spec},{spec_b}", extra=("-TicketBeatSec", "1"), cooldown="14", runner=runner, FAKE_LEASE_REMAIN="70,2700", FAKE_LEG_REMAIN="50,2600")
        self.wait_for_cooldown_ticket(p)
        self.assert_the_taken_ticket_is_there(p)
        self.assertNotRegex(self.batch_log(p), self.COOLDOWN_TICKET_TAKEN, "the seam did not bite: the take reached batch.log")
        self.assert_the_finished_run_took_no_ticket_anew(p)


    def test_a_thread_held_between_the_clock_sample_and_its_open_adds_one_refused_open_past_the_limit_and_no_more(self) -> None:
        # sol r3 on 41be8575 (A3, both helpers): no sample can tell when the open it precedes starts. The clock here jumps by gap right after every sample, the case sol drove.
        now, gap, starts, worst = [0], [0], [], 0
        def clock() -> float:
            sampled = now[0]
            now[0] += gap[0]
            return sampled / 1000
        def sleep(sec: float) -> None:
            now[0] += round(sec * 1000)
        def held(*args: object) -> str:
            starts.append(now[0])
            raise PermissionError(13, "held")
        class Listing:
            def exists(self) -> bool:
                return True
            def glob(self, pattern: str) -> list:
                return ["the ticket"]
        helpers = (("log", lambda limit: read_past_a_hold(held, limit_sec=limit, clock=clock, sleep=sleep)),
                   ("ticket", lambda limit: read_one_ticket(Listing(), limit_sec=limit, clock=clock, sleep=sleep, read=held)))   # type: ignore[arg-type]
        for helper, call in helpers:
            for limit in (0, 40, 5000):
                for g in sorted({0, 1, 9, 10, 25, 49, 50, 51, 500, 750, 2000, 6000, *(max(0, limit + d) for d in (-1, 0, 1))}):
                    now[0], gap[0] = 0, g
                    starts.clear()
                    with self.assertRaises(PermissionError):
                        call(limit / 1000)
                    late = [s for s in starts if s >= limit]
                    case = f"{helper} limit={limit} gap={g} starts={starts[-4:]}"
                    self.assertGreaterEqual(len(late), 1, case)
                    self.assertLessEqual(len(late), 2, case)
                    worst = max(worst, len(late))
        self.assertEqual(worst, 2, "the sweep never reached the gap that straddles the limit")

    def test_every_other_ticket_fault_is_raised_at_once(self) -> None:
        def no_sleep(sec: float) -> None:
            raise AssertionError("it read again")
        def refused(exc: Exception):
            def read(f: Path) -> str:
                raise exc
            return read
        ticket = self.a_ticket_file()
        for body in ("", '{"phase": "cool'):   # the writer publishes with a move: a half-written ticket is a real failure
            with self.subTest(body=body):
                ticket.write_text(body, encoding="utf-8")
                with self.assertRaises(json.JSONDecodeError):
                    read_one_ticket(self.ticket_dir, sleep=no_sleep)
        for exc in (OSError(5, "I/O error"), PermissionError(13, "write protected", str(ticket), 19)):
            with self.subTest(exc=exc), self.assertRaises(type(exc)) as got:
                read_one_ticket(self.ticket_dir, sleep=no_sleep, read=refused(exc))
            self.assertIs(got.exception, exc)
        self.a_ticket_file(name="0000000000000000102-p1-1")
        with self.assertRaisesRegex(AssertionError, r"(?s)one cooldown ticket expected, found \[.*p1-1.*p1-1.*\]\nTHE LOG"):
            read_one_ticket(self.ticket_dir, context=lambda: "THE LOG", sleep=no_sleep)
        for f in self.ticket_dir.iterdir():
            f.unlink()
        with self.assertRaisesRegex(AssertionError, r"one cooldown ticket expected, found \[\]\nTHE LOG"):
            read_one_ticket(self.ticket_dir, context=lambda: "THE LOG", sleep=no_sleep)

    def test_the_ticket_read_limit_holds_for_every_hold_read_and_sleep_time(self) -> None:
        # A fake clock in whole ms. A hold that ends inside the limit is always read, however slow the refused reads and the sleeps are; a longer one is given up on only after a read that started at or
        # past the limit, and that read is the last (adversary A1 on b6b1c9a1: with a slow LISTING a second one followed it).
        now, list_ms = [0], 0
        class Listing:   # the ticket folder: its listing takes list_ms
            @staticmethod
            def exists() -> bool:
                return True
            @staticmethod
            def glob(pattern: str) -> list:
                now[0] += list_ms
                return ["the ticket"]
        for exc in (PermissionError(13, "as open() raises it: no winerror"), PermissionError(13, "x", "f", 32), PermissionError(13, "x", "f", 5), FileNotFoundError(2, "gone")):
            for limit in (0, 40, 5000):
                holds = sorted({*range(0, 6001, 250), *(max(0, limit + d) for d in (-51, -50, -1, 0, 1, 50, 51))})
                for list_ms, read_ms, late_ms, hold in ((n, r, s, h) for n in (0, 30, 300) for r in (0, 10, 300, 3000) for s in (0, 50, 2000) for h in holds):
                    now[0], starts = 0, []
                    def read(f: str) -> str:
                        starts.append(now[0])
                        now[0] += read_ms
                        if starts[-1] < hold:
                            raise exc
                        return '{"phase": "cooldown"}'
                    def sleep(sec: float) -> None:
                        now[0] += round(sec * 1000) + late_ms
                    try:
                        got = read_one_ticket(Listing, limit_sec=limit / 1000, clock=lambda: now[0] / 1000, sleep=sleep, read=read)
                    except type(exc):
                        got = None
                    case = f"{exc!r} limit={limit} list={list_ms} read={read_ms} late={late_ms} hold={hold} starts={starts[-3:]} end={now[0]}"
                    self.assertEqual(got is not None, starts[-1] >= hold, case)
                    if hold <= limit:
                        self.assertIsNotNone(got, case)
                    if got is None:
                        self.assertGreaterEqual(starts[-1], limit, case)
                    self.assertTrue(all(s < limit for s in starts[:-1]), case)
                    self.assertLessEqual(now[0], limit + list_ms + 2 * read_ms + late_ms, case)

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

    def test_an_older_ready_ticket_being_heartbeat_rewritten_is_never_overtaken_by_a_younger_waiter(self) -> None:
        # Grok CoS G4 (#878, 678e5fad): Update-VenueTicket rewrote the ticket IN PLACE (open ReadWrite + FileShare.Read, SetLength(0), Write), so a younger waiter that read the older
        # READY ticket inside that window got BUSY or a truncated body, took it for not ready, made itself head and took the claim. The REAL writer runs in one process while
        # a younger waiter requests the claim in another, over and over: the younger one must never be granted while the older ready ticket stands in the line.
        # CI-FLAKE-VENUE-CLAIM-FIFO-REQUEST-COUNT-1: the race runs for 10 s AND until both counts below are met (a loaded hosted runner fit 5 or 6 requests in the 10 s). Its first 3 rewrites
        # are HELD right before their publish until a whole request of the younger waiter has returned, so the order is proven inside a rewrite whatever the host load, not only when the two happen to
        # overlap. Only the updater runs the copy with that hold; the waiter runs the module itself. A signal that never comes ends at ps()'s own timeout.
        ready, done, enough, sig = self.case / "updater-ready.txt", self.case / "updater-done.txt", self.case / "waiter-enough.txt", self.case / "sig"
        sig.mkdir()
        text, publish = MODULE.read_text(encoding="utf-8"), "        [IO.File]::Move($tmp, $Path, $true)"
        self.assertEqual(text.count(publish), 1, "the ticket writer's publish moved: put the hold right before it")
        hold = (f"        if ([int]$global:HoldsLeft -gt 0) {{ $k = $global:HoldsLeft; $global:HoldsLeft--; [IO.File]::WriteAllText(\"{sig}\\held$k\", '')\n"
                f"            while (-not (Test-Path -LiteralPath \"{sig}\\asked$k\")) {{ Start-Sleep -Milliseconds 20 }} }}\n")
        held_module = copy_with_siblings(MODULE, Path(tempfile.mkdtemp(prefix="held-", dir=self.case)) / "dv", text.replace(publish, hold + publish))
        updater = self.case / "updater.ps1"
        updater.write_text(   # the updater process OWNS the older ticket (a ticket whose owner pid is dead is reaped as stale), so it must stay alive while the race runs
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{held_module}' -Force -DisableNameChecking\n"
            f"$A = New-VenueTicket -Venue bachelor -RunDir 'run-A' -ClaimDir '{self.claims}' -StaleAfterSec 600\n"
            f"[IO.File]::WriteAllText('{ready}', '1')\n"
            "$global:HoldsLeft = 3; $end = [DateTime]::MaxValue; $ok = 0; $other = 0\n"
            f"while ([DateTime]::UtcNow -lt $end -or $ok -le 20 -or -not (Test-Path -LiteralPath '{enough}')) {{\n"
            "  if ((Update-VenueTicket -Ticket $A -Phase 'waiting') -ceq 'OK') { $ok++ } else { $other++ }\n"
            "  if ($global:HoldsLeft -eq 0 -and $end -eq [DateTime]::MaxValue) { $end = [DateTime]::UtcNow.AddSeconds(10) }   # the free race starts after the last hold\n"
            "}\n"
            "$turn = $false; for ($i = 0; $i -lt 10 -and -not $turn; $i++) { $turn = [bool](Request-VenueClaim -Venue bachelor -RunDir 'run-A' -ClaimDir '" + str(self.claims) + "' -Ticket $A).granted }\n"
            f"[IO.File]::WriteAllText('{done}', ('{{0}} {{1}} {{2}}' -f $ok, $other, $turn))\n", encoding="utf-8")
        p = subprocess.Popen([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(updater)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self._children.append(p)
        self.assertTrue(wait_until(ready.exists, 60, every=0.1), "the updater process never started")
        r = self.ps(f"""
$B = New-VenueTicket -Venue bachelor -RunDir 'run-B' -ClaimDir $d
$n = 0; $wins = 0; $k = 3; $held = @()
while (-not (Test-Path -LiteralPath '{done}') -and (Get-Process -Id {p.pid} -ErrorAction Ignore)) {{
  $inside = $k -gt 0 -and (Test-Path -LiteralPath "{sig}\\held$k")
  $r = Request-VenueClaim -Venue bachelor -RunDir 'run-B' -ClaimDir $d -Ticket $B
  if ($r.granted) {{ if (-not (Test-Path -LiteralPath '{done}')) {{ $wins++ }}; [void](Release-VenueClaim -Venue bachelor -Nonce $r.claim.nonce -ClaimDir $d) }}   # adversary A11: a win counts only while the older owner still runs (it may end between this request and the check: it is then reaped as dead-pid, legitimately)
  if ($inside) {{ $held += "$($r.state) at $($r.position)"; [IO.File]::WriteAllText("{sig}\\asked$k", ''); $k-- }}   # only now may the held rewrite land
  $n++
  if ($n -eq 11) {{ [IO.File]::WriteAllText('{enough}', '1') }}
}}
[pscustomobject]@{{ requests = $n; wins = $wins; held = $held }} | ConvertTo-Json -Compress
""")
        p.wait(timeout=60)
        self.assertTrue(done.exists(), f"the updater ended (exit {p.returncode}) before the race did")
        counts = done.read_text(encoding="utf-8").split()
        ok, turn = int(counts[0]), counts[2]
        self.assertEqual(r["held"], ["QUEUED at 2"] * 3, "a request made while the older READY ticket's rewrite was in flight must be queued right behind it")
        self.assertEqual(turn, "True", "the older ticket, first in line and ready, was never given the free claim")
        self.assertGreater(ok, 20, "the older ticket was hardly rewritten: the race was not exercised")
        self.assertGreater(r["requests"], 10, "the younger waiter hardly asked: the race was not exercised")
        self.assertEqual(r["wins"], 0, f"the younger waiter took the claim {r['wins']} times in {r['requests']} requests while the older READY ticket was being rewritten")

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
        def named() -> bool:   # the ready file is there before its text is: a half-written path names no file
            return ready.exists() and Path(ready.read_text(encoding="utf-8").strip()).is_file()
        def holder() -> None:
            if not wait_until(named, 60, every=0.02):
                return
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
            self.wait_for(lambda: self.said_by(p, self.CLAIM_TAKEN_LINE % 2), "batch 2's claim", timeout=170)
        except AssertionError as exc:
            self.fail(f"{exc}\n{quoted(lambda: self.batch_log(p))}")
        log = self.said(p)
        self.assertIn("TICKET_UNAVAILABLE batch=2", log, f"the slow-creation seam did not bite\n{log}")
        def at(pattern: str) -> datetime:
            m = re.search(pattern, log)
            self.assertIsNotNone(m, f"{pattern}\n{log}")
            return datetime.strptime(m.group(1), "%Y-%m-%dT%H:%M:%SZ")
        wait_sec = float(re.search(r"BATCH_WAIT batch=2 reason=\S+ waitSec=([\d.]+)", log).group(1))
        waited = (at(self.CLAIM_TAKEN_LINE % 2) - at(r"(?m)^(\S+) BATCH_WAIT batch=2 ")).total_seconds()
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
        log = self.batch_log(p)   # the checks on r["log"] include absences, so both sinks must be there
        self.assertTrue(log, "batch.log is gone or empty")
        r = {"log": log + "\n" + out, "out": out, "deadline": deadline,"claimLeft": self.claim_path.exists(), "exit": p.returncode,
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
