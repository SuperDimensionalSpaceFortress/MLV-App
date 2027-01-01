"""HEAVY-SLOT-SECOND-SLOT-MEASURED-1: tools/coordination/heavy-slot-ab/ (reader module, driver, evaluator).

PC-MINI3 runs one heavy build slot while its CPU, RAM and (tight) thermals leave room for a second. The card measures a 2-slot setting
in a bounded A/B window in which ONLY the fast-suites pytest ticket takes a 2-slot set (builds stay at count 1). The driver is the only
writer of the switch file; the reader answers 2 only while a live driver says state B. Everything here runs through seams (a scratch
HeavySlot dir, a scratch feed / memory / disk / event probe, a scratch switch and a per-test mutex name): nothing touches the machine
heavy slot, C:\\mlvtmp\\locks or the real feed, and no test opens a heavy-slot mutex.
"""

import concurrent.futures
import contextlib
import json
import math
import os
import random
import re
import shutil
import subprocess
import sys
import threading
import time
import uuid
from datetime import datetime, timedelta, timezone
from hashlib import sha256
from pathlib import Path
from types import SimpleNamespace

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
AB_DIR = REPO_ROOT / "tools" / "coordination" / "heavy-slot-ab"
MODULE = AB_DIR / "HeavySlotAb.psm1"
DRIVER = AB_DIR / "Invoke-HeavySlotAbDriver.ps1"
EVALUATOR = AB_DIR / "Measure-HeavySlotAb.ps1"
PWSH = shutil.which("pwsh.exe") or shutil.which("pwsh")

pytestmark = pytest.mark.skipif(os.name != "nt" or not PWSH, reason="the heavy-slot A/B tools are Windows PowerShell 7 tools")

POLL = 0.3
UTC = timezone.utc
# The one allowance for "a is not later than b" between two UTC stamps: the host may step its UTC clock back a little between them (time
# sync), which reorders an in-order write. It also covers the millisecond cut, and stays far under the 0.5 s a stamp mutant is made late by.
CLOCK_STEP = timedelta(milliseconds=50)


def _in_order(a: datetime, b: datetime) -> bool:
    """a is not later than b, within CLOCK_STEP."""
    return a <= b + CLOCK_STEP


def _ps(args, timeout=120):
    return subprocess.run(
        [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", *args],
        capture_output=True, text=True, timeout=timeout, check=False,
    )


def iso(dt: datetime) -> str:
    dt = dt.astimezone(UTC)
    return dt.strftime("%Y-%m-%dT%H:%M:%S.") + f"{dt.microsecond // 1000:03d}Z"


# ---------------------------------------------------------------------------------------------------------------------------
# this very process, as a "live driver" for hand-written switch files and "live holders" for held records
# ---------------------------------------------------------------------------------------------------------------------------
@pytest.fixture(scope="module")
def me():
    out = _ps(["-Command", f"$p = Get-Process -Id {os.getpid()}; $t = $p.StartTime.ToUniversalTime(); \"$($t.Ticks)|$($t.ToString('o'))\""])
    ticks, start_iso = out.stdout.strip().split("|")
    dead = _ps(["-Command", "$PID"]).stdout.strip()
    return {"pid": os.getpid(), "ticks": int(ticks), "iso": start_iso, "dead_pid": int(dead)}


def switch_doc(me, **over):
    now = datetime.now(UTC)
    doc = {
        "schema": "heavy-slot-ab.v1", "count": 2, "state": "B",
        "windowStartUtc": iso(now - timedelta(minutes=5)), "endUtc": iso(now + timedelta(hours=1)),
        "driverPid": me["pid"], "driverStartTicks": me["ticks"],
    }
    doc.update(over)
    return doc


# ---------------------------------------------------------------------------------------------------------------------------
# 1. the reader
# ---------------------------------------------------------------------------------------------------------------------------
def _read_counts(tmp_path: Path, files: dict) -> dict:
    script = tmp_path / "read-counts.ps1"
    lines = ["$ErrorActionPreference = 'Stop'", f"Import-Module -Force '{MODULE}'"]
    for name, path in files.items():
        lines.append(f"Write-Output ('{name}=' + (Get-HeavySlotAbCount -SwitchPath '{path}'))")
    script.write_text("\n".join(lines) + "\n", encoding="ascii")
    out = _ps(["-File", str(script)])
    assert out.returncode == 0, out.stderr
    return dict(line.split("=", 1) for line in out.stdout.split() if "=" in line)


def test_reader_returns_2_only_for_a_valid_live_b_window(tmp_path, me):
    now = datetime.now(UTC)
    cases = {
        "valid-b": (switch_doc(me), 2),
        "exactly-25h": (switch_doc(me, windowStartUtc=iso(now - timedelta(hours=1)), endUtc=iso(now + timedelta(hours=24))), 2),
        "state-a": (switch_doc(me, state="A", count=1), 1),
        "state-a-count-2": (switch_doc(me, state="A"), 1),
        "reverted": (switch_doc(me, state="REVERTED", count=1), 1),
        "count-3": (switch_doc(me, count=3), 1),
        "count-1-state-b": (switch_doc(me, count=1), 1),
        "count-as-string": (switch_doc(me, count="2"), 1),
        "wrong-schema": (switch_doc(me, schema="heavy-slot-ab.v2"), 1),
        "lowercase-state": (switch_doc(me, state="b"), 1),
        "expired": (switch_doc(me, windowStartUtc=iso(now - timedelta(hours=2)), endUtc=iso(now - timedelta(seconds=5))), 1),
        # adversary r2 A8: a live B driver whose window has not begun (a clock stepped back) must not enable count 2
        "not-started": (switch_doc(me, windowStartUtc=iso(now + timedelta(hours=1)), endUtc=iso(now + timedelta(hours=2))), 1),
        "window-over-25h": (switch_doc(me, windowStartUtc=iso(now - timedelta(hours=1)), endUtc=iso(now + timedelta(hours=24, minutes=1))), 1),
        "end-before-start": (switch_doc(me, windowStartUtc=iso(now + timedelta(hours=2)), endUtc=iso(now + timedelta(hours=1))), 1),
        "driver-dead": (switch_doc(me, driverPid=me["dead_pid"]), 1),
        "pid-reuse": (switch_doc(me, driverStartTicks=me["ticks"] + 10_000_000), 1),
        "no-driver-pid": (switch_doc(me, driverPid=0), 1),
    }
    files = {}
    for name, (doc, _want) in cases.items():
        path = tmp_path / f"{name}.json"
        path.write_text(json.dumps(doc), encoding="ascii")
        files[name] = path
    files["missing"] = tmp_path / "no-such-switch.json"
    malformed = tmp_path / "malformed.json"
    malformed.write_text("{not json", encoding="ascii")
    files["malformed"] = malformed
    empty = tmp_path / "empty.json"
    empty.write_text("", encoding="ascii")
    files["empty"] = empty
    got = _read_counts(tmp_path, files)
    want = {name: str(w) for name, (_d, w) in cases.items()}
    want.update({"missing": "1", "malformed": "1", "empty": "1"})
    assert got == want


def test_the_reader_region_is_one_self_contained_block_for_the_hub_patch():
    text = MODULE.read_text(encoding="ascii")
    assert len(re.findall(r"(?m)^# HEAVY_SLOT_AB_READER v1 BEGIN\s*$", text)) == 1
    assert len(re.findall(r"(?m)^# HEAVY_SLOT_AB_READER v1 END\s*$", text)) == 1
    region = re.search(r"(?s)# HEAVY_SLOT_AB_READER v1 BEGIN(.*?)# HEAVY_SLOT_AB_READER v1 END", text).group(1)
    assert "Import-Module" not in region and "$PSScriptRoot" not in region, "the inlined copy must need nothing from a worktree"
    assert "Get-Process -Id" in region and "Win32_" not in region


# ---------------------------------------------------------------------------------------------------------------------------
# the driver world: scratch HeavySlot dir, feed with a live writer, probe files, switch, window dir, mutex name
# ---------------------------------------------------------------------------------------------------------------------------
FEED_HEADER = "Date,Time,Total CPU Usage [%],CPU Package [C],CPU Package Power [W],Core Thermal Throttling (avg) [Yes/No],Package/Ring Thermal Throttling [Yes/No]\n"


class Feed:
    """The CoreTemp feed: a row every 0.2 s stamped with LOCAL time, like the real one. temp / pause are the test's levers."""

    def __init__(self, path: Path, temp=60.0):
        self.path = path
        self.temp = temp
        self.paused = False
        self._stop = threading.Event()
        path.write_text(FEED_HEADER, encoding="ascii")
        self._row()
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def _row(self):
        began, now = time.monotonic(), datetime.now()
        stamp = now.strftime("%d.%m.%Y,%H:%M:%S.") + f"{now.microsecond // 1000:03d}"
        with open(self.path, "a", encoding="ascii") as fh:
            fh.write(f"{stamp},20.0,{self.temp},40.0,No,No\n")
        self.moved = began     # read before the append and kept once it is done: a delay anywhere makes the row older, never fresher

    def _run(self):
        while not self._stop.wait(0.2):
            if not self.paused:
                try:
                    self._row()
                except OSError:
                    pass

    def close(self):
        self._stop.set()
        self._thread.join(timeout=2)


def _complete_lines(path: Path) -> list:
    """The lines of one of the driver's logs that are written to their end (the newline is there)."""
    if not path.exists():
        return []
    return [line for line in path.read_text(encoding="utf-8").split("\n")[:-1] if line.strip()]


class World:
    def __init__(self, root: Path, name: str, me: dict, marker=True, pin_ok=True, feed_fresh=True):
        self.root = root / name
        self.root.mkdir(parents=True)
        self.me = me
        self.hs = self.root / "hs"
        (self.hs / "bin").mkdir(parents=True)
        (self.hs / "held").mkdir()
        (self.hs / "receipts").mkdir()
        (self.hs / "ledger.jsonl").write_text("", encoding="ascii")
        body = b"# fake heavy-slot.ps1 for test_heavy_slot_ab\n"
        (self.hs / "bin" / "heavy-slot.ps1").write_bytes(body)
        self.pin = sha256(body).hexdigest() if pin_ok else "0" * 64
        self.fast = self.root / "fast-suites-for-diff.ps1"
        self.fast.write_text("# HEAVY_SLOT_AB_READER v1\n" if marker else "# nothing here\n", encoding="ascii")
        self.feed_path = self.root / "feed.csv"
        self.feed = Feed(self.feed_path)
        if not feed_fresh:
            self.feed.close()
            old = datetime.now() - timedelta(minutes=10)
            self.feed_path.write_text(FEED_HEADER + old.strftime("%d.%m.%Y,%H:%M:%S.000") + ",20.0,60.0,40.0,No,No\n", encoding="ascii")
        self.memory = self.root / "memory.json"
        self.set_memory(70.0, 60.0)
        self.disk = self.root / "disk.json"
        self.set_disk(500.0)
        self.event = self.root / "event.txt"
        self.event.write_text("0", encoding="ascii")
        self.switch = self.root / "switch.json"
        self.window = self.root / "window"
        self.mutex = "Global\\MLV-HeavySlotAbDriver-test-" + uuid.uuid4().hex[:12]
        self.stdout = self.root / "driver.out.txt"
        self.stderr = self.root / "driver.err.txt"
        self.children = []     # every driver that start() ran: close() lets none of them outlive the test

    def feed_moved_at(self):
        """When the writer began to append the feed's last row, on time.monotonic()'s clock (not the time somebody saw the row)."""
        return self.feed.moved

    def set_memory(self, commit, phys):
        self.memory.write_text(json.dumps({"freeCommitGB": commit, "freePhysGB": phys}), encoding="ascii")

    def set_disk(self, gib):
        self.disk.write_text(json.dumps({"freeGiB": gib}), encoding="ascii")

    def add_holder(self, ticket, slot, cls="shared", whole=False):
        rec = {"ticket": ticket, "label": f"mlv:TEST:{'build' if slot == 0 else 'pytest'}", "class": cls, "wholeMachine": whole,
               "slotName": "Global\\HeavySlot", "slotCount": 2, "slots": [slot], "pid": self.me["pid"], "pidStart": self.me["iso"], "phase": "running"}
        (self.hs / "held" / f"{ticket}.json").write_text(json.dumps(rec), encoding="ascii")

    def append_ledger(self, row: dict):
        with open(self.hs / "ledger.jsonl", "a", encoding="ascii") as fh:
            fh.write(json.dumps(row) + "\n")

    def args(self, hours, block_minutes, extra=(), poll=POLL):
        return [
            PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(DRIVER),
            "-WindowDir", str(self.window), "-Hours", str(hours), "-BlockMinutes", str(block_minutes), "-PollSeconds", str(poll),
            "-SwitchPath", str(self.switch), "-HeavySlotDir", str(self.hs), "-CoreTempFeed", str(self.feed_path),
            "-MemoryProbeFile", str(self.memory), "-EventProbeFile", str(self.event), "-DiskProbeFile", str(self.disk),
            "-FastSuitesPath", str(self.fast), "-PinSha", self.pin, "-MutexName", self.mutex, "-NoPerfProbe", *extra,
        ]

    def start(self, hours, block_minutes, extra=(), poll=POLL):
        out = open(self.stdout, "ab")
        err = open(self.stderr, "ab")
        child = subprocess.Popen(self.args(hours, block_minutes, extra, poll), stdout=out, stderr=err)
        self.children.append(child)
        return child

    def text(self):
        return self.stdout.read_text(errors="replace") + self.stderr.read_text(errors="replace")

    def switch_doc(self):
        try:
            return json.loads(self.switch.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return None

    def sample_lines(self):
        return _complete_lines(self.window / "ab-samples.jsonl")

    def row_lines(self):
        return _complete_lines(self.window / "ab-blocks.jsonl")

    def samples(self):
        return [json.loads(line) for line in self.sample_lines()]

    def blocks(self):
        return [json.loads(line) for line in self.row_lines()]

    def receipt(self):
        path = self.window / "ab-receipt.json"
        return json.loads(path.read_text(encoding="utf-8")) if path.exists() else None

    def close(self):
        """Ends a driver that still runs (an assertion failed, or a wait ran out) and waits for it, then stops the feed."""
        try:
            for child in self.children:
                if child.poll() is None:
                    child.kill()
                    child.wait(timeout=60)
        finally:
            self.feed.close()


def _wait(pred, timeout, step=0.05):
    """The first truthy value of `pred`. The bound only makes a test end. The look that gives up starts at or after the deadline, for a host
    that slept through it, and takes a true answer that came late: it is still true. A caller that may not START anything late asks its own
    deadline afterwards."""
    end = time.monotonic() + timeout
    while True:
        late = time.monotonic() >= end
        value = pred()
        if value:
            return value
        if late:
            return None
        time.sleep(step)


def _sleep_until(when: datetime):
    time.sleep(max(0.0, (when - datetime.now(UTC)).total_seconds()))


def _reader_counts(tmp: Path, switch: Path) -> int:
    return int(_read_counts(tmp, {"x": switch})["x"])


def _is_live_b(doc) -> bool:
    return bool(doc) and doc.get("state") == "B" and doc.get("count") == 2


def _hold_live_b(switch: Path):
    """The switch, open and saying a live B / count 2, or None. The handle is taken BEFORE the record is read, and the record is read through
    it: it is not delete-shared, so the driver cannot replace the file while it is open and what was read stays true."""
    try:
        holder = open(switch, "rb", buffering=0)
    except OSError:
        return None
    if _is_live_b(_record(holder.read().decode("ascii", "replace"))):
        return holder
    holder.close()
    return None


def _read_during_b(w: "World", tmp: Path, timeout=120):
    """r8 (CI run 44317290799 shard 8/8): the reader's answer DURING a B block, by handshake, not by timing.

    A cold pwsh reader on a loaded hosted runner (17 drivers at once) can start after the 12 s B block has already rolled to A, and then
    reads 1 for a reason the test is not asking about. The driver rewrites the switch file only when a block changes or it reverts, so a
    read counts only when the switch file is BYTE-IDENTICAL, and a live B / count 2, both before and after the reader ran. When the file
    changed during the read, that read is no evidence either way, and the next B block is read again. When the bracket holds and the
    reader still says 1, that is the defect, returned at once. Returns (count or None, attempts); attempts name every bracket tried.
    The reader is not called once `timeout` has passed: a B block first seen that late gives None, which no caller accepts. A call made
    in time writes its script and starts pwsh, which can happen after the limit and run on up to its own 120 s."""
    end = time.monotonic() + timeout
    attempts = []
    while time.monotonic() < end:
        def b_bytes():
            try:
                raw = w.switch.read_bytes()
                return raw if _is_live_b(json.loads(raw.decode("utf-8"))) else None
            except (OSError, ValueError):
                return None
        before = _wait(b_bytes, max(0.1, end - time.monotonic()))
        if not before or time.monotonic() >= end:
            break
        got = _reader_counts(tmp, w.switch)
        try:
            after = w.switch.read_bytes()
        except OSError:
            after = None
        held = after == before
        attempts.append({"read": got, "bracket_held": held})
        if held:
            return got, attempts
    return None, attempts


# ---------------------------------------------------------------------------------------------------------------------------
# 2. hard aborts: each reverts the switch to count 1 within a few polls and the receipt names the reason
# ---------------------------------------------------------------------------------------------------------------------------
def _hold_a_ticket(w: World, name="t1"):
    w.add_holder(name, 0)


def _receipt_unreadable_then_valid(w):
    path = w.hs / "receipts" / (datetime.now(UTC).strftime("%Y%m%dT%H%M%S") + "998Z-2-fedcba.json")
    path.write_text('{"ticket": "x4", "class": "shar', encoding="ascii")   # half written
    threading.Timer(1.0, lambda: path.write_text(json.dumps({"ticket": "x4", "class": "shared", "wholeMachine": True}), encoding="ascii")).start()


ABORTS = {
    # name: (driver extra args, setup(w), flip(w) -> condition delay seconds, expected reason prefix, max samples after the flip)
    "thermal-cap": (["-CapSeconds", "0.3", "-CapWindowSeconds", "10"], None, lambda w: setattr(w.feed, "temp", 96.0), 0.0, "thermal-cap", 5),
    "warm-while-2": (["-WarmWindowSeconds", "2", "-WarmFraction", "0.3"], lambda w: (w.add_holder("h0", 0), w.add_holder("h1", 1)),
                     lambda w: setattr(w.feed, "temp", 91.0), 0.0, "warm-while-2", 6),
    # r6 (CI run 44298772131 shard 8/8): a 1.0 s stale-feed limit fired BEFORE the flip on a loaded runner (15 drivers at once), so the B
    # read lost the race. 6 s keeps the abort tied to the pause; the cap counts polls at 0.3 s across the 6 s plus slack.
    "stale-feed": (["-FeedAbortSeconds", "6.0"], None, lambda w: setattr(w.feed, "paused", True), 6.0, "stale-feed", 30),
    "low-memory": ([], None, lambda w: w.set_memory(5.0, 60.0), 0.0, "low-memory", 4),
    "event-2004": ([], None, lambda w: w.event.write_text("1", encoding="ascii"), 0.0, "event-2004", 3),
    "low-disk": ([], None, lambda w: w.set_disk(10.0), 0.0, "low-disk", 3),
    "unguarded": ([], None, lambda w: w.append_ledger({"at": iso(datetime.now(UTC)), "event": "unguarded", "ticket": "u1", "label": "mlv:X:build", "reason": "t"}), 0.0, "unguarded", 3),
    "exclusive-admit-ledger": ([], None, lambda w: w.append_ledger({"at": iso(datetime.now(UTC)), "event": "admit", "ticket": "x1", "label": "mlv:X:build", "class": "exclusive"}), 0.0, "exclusive-admit", 3),
    "exclusive-admit-receipt": ([], None, lambda w: (w.hs / "receipts" / (datetime.now(UTC).strftime("%Y%m%dT%H%M%S") + "999Z-1-abcdef.json")).write_text(
        json.dumps({"ticket": "x2", "class": "shared", "wholeMachine": True}), encoding="ascii"), 0.0, "exclusive-admit", 3),
    "exclusive-admit-held": ([], None, lambda w: w.add_holder("x3", 0, whole=True), 0.0, "exclusive-admit", 3),
    "stop-file": ([], None, lambda w: (w.window / "ab-stop").write_text("stop", encoding="ascii"), 0.0, "stop-file", 3),
    # adversary pass r1 (A3): an event probe that cannot be read is never "zero events"
    "event-unreadable": ([], None, lambda w: w.event.write_text("not-a-number", encoding="ascii"), 0.0, "event-2004-unreadable", 5),
    # adversary pass r1 (A5): a receipt named for an enqueue time BEFORE the window (the ticket queued earlier, finished inside the window)
    "exclusive-admit-receipt-queued-before-window": ([], None, lambda w: (w.hs / "receipts" / "20200101T000000000Z-9-abcdef.json").write_text(
        json.dumps({"ticket": "x5", "class": "shared", "wholeMachine": True}), encoding="ascii"), 0.0, "exclusive-admit", 3),
    # adversary pass r1 (A4): a receipt that is half-written on the first scan and valid a second later is not marked seen
    "exclusive-admit-receipt-unreadable-first": ([], None, lambda w: _receipt_unreadable_then_valid(w), 1.0, "exclusive-admit", 9),
}


def _run_abort(root: Path, name: str, me: dict) -> dict:
    extra, setup, flip, delay, _reason, _cap = ABORTS[name]
    w = World(root, name, me)
    result = {"name": name, "w": w}
    try:
        if setup:
            setup(w)
        proc = w.start(0.2, 0.2, extra)
        result["proc"] = proc
        sees_b = _wait(lambda: (w.switch_doc() or {}).get("state") == "B" and (w.switch_doc() or {}).get("count") == 2, 60)
        result["saw_b"] = bool(sees_b)
        result["reader_before"], result["reader_attempts"] = _read_during_b(w, root / name) if sees_b else (None, [])
        flipped = datetime.now(UTC)
        flip(w)
        result["flipped"] = flipped
        try:
            result["exit"] = proc.wait(timeout=60)
        except subprocess.TimeoutExpired:
            proc.kill()
            result["exit"] = "timeout"
        result["after_flip"] = [s for s in w.samples() if datetime.strptime(s["utc"], "%Y-%m-%dT%H:%M:%S.%fZ").replace(tzinfo=UTC) > flipped]
        result["receipt"] = w.receipt()
        result["switch"] = w.switch_doc()
        result["reader_after"] = _reader_counts(root / name, w.switch)
        result["text"] = w.text()
    finally:
        w.close()
    return result


@pytest.fixture(scope="module")
def abort_results(tmp_path_factory, me):
    root = tmp_path_factory.mktemp("aborts")
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(ABORTS)) as pool:
        futures = {name: pool.submit(_run_abort, root, name, me) for name in ABORTS}
        return {name: fut.result() for name, fut in futures.items()}


class _SwitchOnly:
    def __init__(self, switch: Path):
        self.switch = switch


def test_r8_a_read_whose_b_block_rolled_during_the_read_is_discarded_and_read_again(tmp_path, me, monkeypatch):
    # CI run 44317290799 shard 8/8: the B block rolled to A while a slow reader started, the reader said 1, the test failed. The handshake
    # must discard that read (the switch bytes changed) and read again in the next B block, with no sleep standing in for the ordering.
    switch = tmp_path / "switch.json"
    b1 = json.dumps(switch_doc(me))
    switch.write_text(b1, encoding="ascii")
    calls = []

    def fake_reader(_tmp, path):
        calls.append(1)
        if len(calls) == 1:
            path.write_text(json.dumps(switch_doc(me, state="A", count=1)), encoding="ascii")   # the block rolled under the reader
            threading.Timer(0.3, lambda: path.write_text(json.dumps(switch_doc(me, windowStartUtc=iso(datetime.now(UTC)))), encoding="ascii")).start()
            return 1
        return 2

    monkeypatch.setattr(sys.modules[__name__], "_reader_counts", fake_reader)
    got, attempts = _read_during_b(_SwitchOnly(switch), tmp_path, timeout=10)
    assert got == 2 and attempts == [{"read": 1, "bracket_held": False}, {"read": 2, "bracket_held": True}], attempts


def test_r8_a_read_inside_a_held_b_bracket_that_says_1_is_returned_not_retried(tmp_path, me, monkeypatch):
    # The other half: the handshake must not hide a real reader defect by retrying until it happens to see 2.
    switch = tmp_path / "switch.json"
    switch.write_text(json.dumps(switch_doc(me)), encoding="ascii")
    monkeypatch.setattr(sys.modules[__name__], "_reader_counts", lambda _tmp, _path: 1)
    got, attempts = _read_during_b(_SwitchOnly(switch), tmp_path, timeout=10)
    assert got == 1 and attempts == [{"read": 1, "bracket_held": True}], attempts


def test_the_reader_is_not_called_after_the_deadline_wherever_the_b_block_and_the_reads_fall(tmp_path, monkeypatch):
    # sol r12: a budget of 1 s, and a B block first visible at 1.010 s on the last look, started the reader and gave its count
    class Switch:
        """The switch file: a B block from `from_ms` on, new bytes for every reader when `rolls`; one read of it takes `read_ms`."""

        def __init__(self, clock, from_ms, read_ms, rolls):
            self.switch, self.clock, self.from_ms, self.read_ms, self.rolls, self.starts = self, clock, from_ms, read_ms, rolls, []

        def read_bytes(self):
            self.clock.ms += self.read_ms
            if self.clock.ms < self.from_ms:
                raise OSError("no switch yet")
            return json.dumps({"state": "B", "count": 2, "roll": len(self.starts) if self.rolls else 0}).encode("ascii")

    late = answered = 0
    for from_ms in [1_010, *range(0, 1_201, 25)]:
        for read_ms in (0, 10, 60, 400):
            for reader_ms in (0, 300, 5_000):
                for rolls in (False, True):
                    if rolls and not read_ms + reader_ms:
                        continue     # a block that rolls under a reader that takes no time
                    clock = _Clock()
                    fake = Switch(clock, from_ms, read_ms, rolls)

                    def reader(_tmp, _switch):
                        fake.starts.append(clock.ms)
                        clock.ms += reader_ms
                        return 2

                    monkeypatch.setattr(sys.modules[__name__], "time", clock)
                    monkeypatch.setattr(sys.modules[__name__], "_reader_counts", reader)
                    got, attempts = _read_during_b(fake, tmp_path, timeout=1.0)
                    case = (from_ms, read_ms, reader_ms, rolls, fake.starts, got, attempts)
                    assert all(start < 1_000 for start in fake.starts), case
                    assert got == (2 if fake.starts and not rolls else None), case
                    assert len(attempts) == len(fake.starts), case
                    late += not fake.starts
                    answered += got == 2
    assert late and answered, (late, answered)


@pytest.mark.parametrize("name", sorted(ABORTS))
def test_each_hard_abort_reverts_the_switch_and_names_its_reason(abort_results, name):
    r = abort_results[name]
    _extra, _setup, _flip, _delay, reason, max_samples = ABORTS[name]
    assert r["saw_b"], f"the driver never reached a B block: {r['text']}"
    assert r["reader_before"] == 2, ("the reader must read 2 during the B block, before the abort condition", r["reader_attempts"], r["text"])
    assert r["exit"] == 3, r["text"]
    assert r["receipt"] is not None and r["receipt"]["state"] == "ABORTED", r["text"]
    assert r["receipt"]["reason"].startswith(reason), r["receipt"]
    assert r["receipt"]["switchFinal"] == "REVERTED"
    assert r["switch"]["state"] == "REVERTED" and r["switch"]["count"] == 1
    assert r["reader_after"] == 1
    assert len(r["after_flip"]) <= max_samples, f"{len(r['after_flip'])} polls after the condition (cap {max_samples})"
    assert f"AB_ABORT reason={reason}" in r["text"]


# ---------------------------------------------------------------------------------------------------------------------------
# 3. + 6. normal end (REVERTED and DONE) and block alternation A,B,A,B...  (one run: 6 blocks of 4.2 s)
# ---------------------------------------------------------------------------------------------------------------------------
def test_a_normal_window_alternates_a_b_and_ends_reverted_and_done(tmp_path, me):
    w = World(tmp_path, "normal", me)
    try:
        proc = w.start(0.007, 0.07)
        seen = []

        def poll():
            doc = w.switch_doc()
            if doc and (not seen or seen[-1] != (doc["state"], doc["count"])):
                seen.append((doc["state"], doc["count"]))
            return proc.poll() is not None

        _wait(poll, 90, 0.05)
        assert proc.wait(timeout=30) == 0, w.text()
        blocks = w.blocks()
        assert [b["state"] for b in blocks] == ["A", "B", "A", "B", "A", "B"]
        assert [b["count"] for b in blocks] == [1, 2, 1, 2, 1, 2]
        assert [b["block"] for b in blocks] == list(range(6))
        assert blocks[0]["state"] == "A", "a window always starts with A"
        receipt = w.receipt()
        assert receipt["state"] == "DONE" and receipt["switchFinal"] == "REVERTED" and receipt["blocks"] == 6
        doc = w.switch_doc()
        assert doc["state"] == "REVERTED" and doc["count"] == 1
        assert _reader_counts(tmp_path, w.switch) == 1
        assert ("B", 2) in seen and seen[0] == ("A", 1), seen
        rows = w.samples()
        assert len(rows) >= 20
        for key in ("utc", "block", "state", "holders", "labels", "slots", "temp_c", "cpu_pct", "package_w", "free_commit_gb", "free_phys_gb", "c_free_gib"):
            assert key in rows[0], key
        assert '"state":"DONE"' in (w.window / "ab-receipt.json").read_text(encoding="utf-8")
    finally:
        w.close()


# ---------------------------------------------------------------------------------------------------------------------------
# 4. killing the driver (the test's own child handle) turns the reader to 1 at once
# ---------------------------------------------------------------------------------------------------------------------------
def test_killing_the_driver_makes_the_reader_return_1_at_once(tmp_path, me):
    w = World(tmp_path, "kill", me)
    try:
        proc = w.start(0.2, 0.2)
        assert _wait(lambda: (w.switch_doc() or {}).get("state") == "B", 60), w.text()
        got, attempts = _read_during_b(w, tmp_path)   # r8: by handshake on the switch bytes, not by how fast pwsh starts
        assert got == 2, (attempts, w.text())
        proc.kill()
        proc.wait(timeout=30)
        doc = w.switch_doc()
        assert doc["count"] == 2 and doc["state"] == "B", "a killed driver cannot revert the file, so the reader must not trust it"
        assert _reader_counts(tmp_path, w.switch) == 1
    finally:
        w.close()


# ---------------------------------------------------------------------------------------------------------------------------
# 5. every preflight refusal leaves no switch at count 2 and writes nothing else
# ---------------------------------------------------------------------------------------------------------------------------
REFUSALS = {
    "sha-mismatch": (dict(pin_ok=False), "heavy-slot-sha-mismatch"),
    "marker-missing": (dict(marker=False), "fast-suites-reader-marker-missing"),
    "feed-stale": (dict(feed_fresh=False), "feed-stale"),
    "low-commit": (dict(), "low-commit"),
    "low-disk": (dict(), "low-disk"),
}


def _run_refusal(root: Path, name: str, me: dict) -> dict:
    kwargs, _reason = REFUSALS[name]
    w = World(root, name, me, **kwargs)
    try:
        if name == "low-commit":
            w.set_memory(12.0, 60.0)
        if name == "low-disk":
            w.set_disk(39.0)
        w.switch.write_text(json.dumps(switch_doc(me)), encoding="ascii")   # a stale count-2 switch left behind by something else
        before = _reader_counts(root / name, w.switch)
        out = subprocess.run(w.args(0.05, 0.05), capture_output=True, text=True, timeout=120)
        return {"w": w, "before": before, "exit": out.returncode, "text": out.stdout + out.stderr, "after": _reader_counts(root / name, w.switch),
                "switch": w.switch_doc(), "window_exists": w.window.exists()}
    finally:
        w.close()


@pytest.fixture(scope="module")
def refusal_results(tmp_path_factory, me):
    root = tmp_path_factory.mktemp("refusals")
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(REFUSALS)) as pool:
        futures = {name: pool.submit(_run_refusal, root, name, me) for name in REFUSALS}
        return {name: fut.result() for name, fut in futures.items()}


@pytest.mark.parametrize("name", sorted(REFUSALS))
def test_every_preflight_refusal_leaves_no_switch_at_count_2(refusal_results, name):
    r = refusal_results[name]
    assert r["before"] == 2, "the test's own pre-seeded switch must read 2 before the driver runs"
    assert r["exit"] == 2, r["text"]
    assert f"AB_REFUSED reason={REFUSALS[name][1]}" in r["text"], r["text"]
    assert r["after"] == 1 and r["switch"]["count"] == 1 and r["switch"]["state"] == "REVERTED"
    assert not r["window_exists"], "a refusal writes nothing else: no window dir, no samples, no receipt"
    assert "AB_BLOCK" not in r["text"]


@pytest.mark.parametrize("bad_kind", ["malformed", "mixed", "trailing-comma", "empty"])
def test_dual_pin_driver_refuses_empty_or_malformed_allowlists(tmp_path, me, bad_kind):
    w = World(tmp_path, f"badpin-{bad_kind}", me)
    try:
        if bad_kind == "malformed":
            w.pin = " , not-a-sha , "
        elif bad_kind == "mixed":
            w.pin = f"{w.pin},not-a-sha"
        elif bad_kind == "trailing-comma":
            w.pin = f"{w.pin},"
        else:
            w.pin = ""
        out = subprocess.run(w.args(0.05, 0.05), capture_output=True, text=True, timeout=120)
        assert out.returncode == 2, out.stdout + out.stderr
        assert "AB_REFUSED reason=heavy-slot-sha-mismatch" in out.stdout, out.stdout
        assert not w.window.exists()
    finally:
        w.close()


def test_a_second_driver_is_refused_and_leaves_the_first_ones_switch_alone(tmp_path, me):
    w = World(tmp_path, "twice", me)
    try:
        first = w.start(0.05, 0.05)
        assert _wait(lambda: (w.switch_doc() or {}).get("driverPid") == first.pid, 60), w.text()
        w2_window = w.root / "window2"
        args = w.args(0.05, 0.05)
        args[args.index("-WindowDir") + 1] = str(w2_window)
        second = subprocess.run(args, capture_output=True, text=True, timeout=120)
        assert second.returncode == 2 and "AB_REFUSED reason=driver-running" in second.stdout
        assert not w2_window.exists()
        doc = w.switch_doc()
        assert doc["driverPid"] == first.pid and doc["state"] in ("A", "B"), "the first driver's switch must not be rewritten by the refused one"
        (w.window / "ab-stop").write_text("stop", encoding="ascii")
        assert first.wait(timeout=60) == 3
    finally:
        w.close()


# ---------------------------------------------------------------------------------------------------------------------------
# 8. static: nothing in the folder can reach the live slot or a process census
# ---------------------------------------------------------------------------------------------------------------------------
FORBIDDEN_SURFACE = {
    "status passed as a heavy-slot verb": re.compile(r"heavy-slot(?:\.cmd|\.ps1)?['\"`]?\s+status\b|['\"]status['\"]", re.I),
    "a Global\\HeavySlot mutex name": re.compile(r"Global\\+HeavySlot", re.I),
    "a mutex wait": re.compile(r"WaitOne|WaitAny|WaitHandle", re.I),
    "a Win32_Process query (filtered or not)": re.compile(r"Win32_Process|wmic", re.I),
    "a heavy-slot launch": re.compile(r"heavy-slot\.cmd['\"]?\)?\s+(?:run|exclusive|status)\b", re.I),
}


def _forbidden_surface_hits(text: str) -> list:
    # r9 hardening (Sol r8 DC-01): a name built from quoted pieces ('heavy-' + 'slot.cmd', "Win32_" + "Process") must read as the name it builds,
    # so the pieces are joined (PowerShell '+' and a plain adjacency of the two quote styles) BEFORE the patterns run.
    joined = re.sub(r"""['"]\s*\+\s*['"]""", "", text)
    return [what for what, rx in FORBIDDEN_SURFACE.items() if rx.search(text) or rx.search(joined)]


def test_no_file_in_the_folder_touches_the_live_slot_or_a_process_census():
    files = sorted(p for p in AB_DIR.iterdir() if p.is_file())
    assert {p.name for p in files} >= {"HeavySlotAb.psm1", "Invoke-HeavySlotAbDriver.ps1", "Measure-HeavySlotAb.ps1", "README.md"}
    for path in files:
        hits = _forbidden_surface_hits(path.read_text(encoding="utf-8"))
        assert not hits, f"{path.name} contains {hits}"


def test_r9_the_forbidden_surface_scan_sees_through_concatenated_spellings():
    assert "a heavy-slot launch" in _forbidden_surface_hits("& ('heavy-' + 'slot.cmd') run x")   # a parenthesized built name then a verb
    assert "a heavy-slot launch" in _forbidden_surface_hits("& 'heavy-'+'slot.cmd' run build")
    assert "a heavy-slot launch" in _forbidden_surface_hits('& "heavy-" + "slot.cmd" exclusive build')
    assert "a Win32_Process query (filtered or not)" in _forbidden_surface_hits("Get-CimInstance ('Win32_' + 'Process')")
    assert "a mutex wait" in _forbidden_surface_hits("$m.'Wait'+'One'(1)")
    assert _forbidden_surface_hits("Write-Output 'heavy-slot is quiet'") == []


def test_the_driver_never_removes_the_switch_file():
    text = DRIVER.read_text(encoding="ascii")
    for rx in (r"Remove-Item", r"::Delete\(", r"\.Delete\(", r"Clear-Content", r"\bdel\b", r"\brm\b"):
        assert not re.search(rx, text), rx
    # r6 (a): the atomic temp-and-move lives in the ONE shared writer, which the driver's Write-AtomicText calls
    assert "REVERTED" in text and "Write-HeavySlotAbFile -Path $Path -Text $Text" in text, "revert is an atomic rewrite through the shared writer"
    module = MODULE.read_text(encoding="ascii")
    writer = re.search(r"(?s)function Write-HeavySlotAbFile \{(.*?)\n\}", module).group(1)
    assert "[IO.File]::Move($tmp, $Path, $true)" in writer and "FileMode]::CreateNew" in writer
    assert "[IO.File]::Delete($tmp)" in writer and "Delete($Path" not in writer, "the writer only ever removes its own temp name"


# ---------------------------------------------------------------------------------------------------------------------------
# 7. the evaluator on synthetic receipts and ledger
# ---------------------------------------------------------------------------------------------------------------------------
T0 = datetime(2026, 1, 5, 0, 0, 0, tzinfo=UTC)
BLOCK_MIN = 30
N_BLOCKS = 6


def iso7(dt):
    return dt.astimezone(UTC).strftime("%Y-%m-%dT%H:%M:%S.") + f"{dt.microsecond:06d}0Z"


def block_start(k):
    return T0 + timedelta(minutes=BLOCK_MIN * k)


def pct(values, p):
    v = sorted(values)
    return round(v[max(1, math.ceil(p / 100 * len(v))) - 1], 3)


A_BUILD = [100, 150, 200, 250, 300, 350, 400, 450, 500, 550, 600, 650, 700, 800, 1000]
A_PYTEST = [10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110, 120]


def _scale(values, f):
    return [round(v * f, 3) for v in values]


def build_window(root: Path, name: str, *, b_build=None, b_pytest=None, a_hold=60.0, b_hold=62.0, b_temp=85.0, b_freq=4400.0, a_freq=4500.0,
                 a_build=None, a_pytest=None, dead=0, reaped=0, spill=False, receipt_state="DONE", receipt_reason="window-complete",
                 b_commit=60.0, a2_holders=1, b_slot_count=2):
    a_build = A_BUILD if a_build is None else a_build
    a_pytest = A_PYTEST if a_pytest is None else a_pytest
    b_build = _scale(A_BUILD, 0.5) if b_build is None else b_build
    b_pytest = _scale(A_PYTEST, 0.2) if b_pytest is None else b_pytest
    win = root / name / "window"
    hs = root / name / "hs"
    (hs / "receipts").mkdir(parents=True)
    win.mkdir(parents=True)
    ledger = []
    blocks = []
    arms = {"A": [0, 2, 4], "B": [1, 3, 5]}
    for k in range(N_BLOCKS):
        blocks.append({"utc": iso(block_start(k)), "block": k, "state": "AB"[k % 2], "count": 1 + k % 2, "startUtc": iso(block_start(k)),
                       "endUtc": iso(block_start(k + 1)), "windowStartUtc": iso(T0), "windowEndUtc": iso(block_start(N_BLOCKS))})
    counter = [0]

    def ticket(state, blk, kind, wait, hold, slot_count):
        counter[0] += 1
        tid = f"t{counter[0]:03d}"
        enq = block_start(blk) + timedelta(seconds=30 * (counter[0] % 9 + 1))
        adm = enq + timedelta(seconds=wait)
        fin = adm + timedelta(seconds=hold)
        label = f"mlv:CARD{counter[0] % 3}:{kind}"
        rec = {"ticket": tid, "label": label, "class": "shared", "wholeMachine": False, "slotName": "Global\\HeavySlot", "slotCount": slot_count, "slots": [0],
               "enqueuedAt": iso7(enq), "admittedAt": iso7(adm), "finishedAt": iso7(fin), "waitedMs": int(wait * 1000), "exit": {"source": "child", "code": 0}}
        (hs / "receipts" / f"{tid}.json").write_text(json.dumps(rec), encoding="ascii")
        ledger.append({"at": iso7(adm), "event": "admit", "ticket": tid, "label": label, "class": "shared", "waitedMs": int(wait * 1000)})
        ledger.append({"at": iso7(fin), "event": "exit", "ticket": tid, "label": label, "source": "child", "code": 0})

    for state, ws_build, ws_pytest, hold, sc in (("A", a_build, a_pytest, a_hold, 1), ("B", b_build, b_pytest, b_hold, b_slot_count)):
        for i, w in enumerate(ws_build):
            ticket(state, arms[state][i % 3], "build", w, hold, 1)
        for i, w in enumerate(ws_pytest):
            ticket(state, arms[state][i % 3], "pytest", w, 40.0, sc)
    if spill:   # enqueued 20 s before the A/B edge, admitted 5 s after it: a wait that crosses a block edge
        counter[0] += 1
        enq = block_start(1) - timedelta(seconds=20)
        adm = block_start(1) + timedelta(seconds=5)
        rec = {"ticket": "spill1", "label": "mlv:SPILL:build", "class": "shared", "wholeMachine": False, "slotCount": 1, "slots": [0], "enqueuedAt": iso7(enq),
               "admittedAt": iso7(adm), "finishedAt": iso7(adm + timedelta(seconds=60)), "waitedMs": 25000, "exit": {"source": "child", "code": 0}}
        (hs / "receipts" / "spill1.json").write_text(json.dumps(rec), encoding="ascii")
        ledger.append({"at": iso7(adm), "event": "admit", "ticket": "spill1", "label": "mlv:SPILL:build", "class": "shared"})
        ledger.append({"at": iso7(adm + timedelta(seconds=60)), "event": "exit", "ticket": "spill1", "label": "mlv:SPILL:build", "source": "child", "code": 0})
    for i in range(dead):    # admitted, never exited, no receipt: a holder that died
        ledger.append({"at": iso7(block_start(1) + timedelta(minutes=2 + i)), "event": "admit", "ticket": f"dead{i}", "label": "mlv:DEAD:pytest", "class": "shared", "waitedMs": 9999000})
    for i in range(reaped):  # a held record the status sweep reaped
        ledger.append({"at": iso7(block_start(2) + timedelta(minutes=2 + i)), "event": "admit", "ticket": f"reaped{i}", "label": "mlv:REAPED:build", "class": "shared", "waitedMs": 8888000})
        ledger.append({"at": iso7(block_start(2) + timedelta(minutes=20 + i)), "event": "reaped", "kind": "held", "ticket": f"reaped{i}", "pid": 1})
    ledger.append({"at": iso7(T0 - timedelta(hours=3)), "event": "admit", "ticket": "before1", "label": "mlv:OLD:build", "class": "shared", "waitedMs": 7777000})
    (hs / "ledger.jsonl").write_text("\n".join(json.dumps(r) for r in ledger) + "\n", encoding="ascii")
    (win / "ab-blocks.jsonl").write_text("\n".join(json.dumps(b) for b in blocks) + "\n", encoding="ascii")
    samples = []
    for k in range(N_BLOCKS):
        state = "AB"[k % 2]
        for m in range(BLOCK_MIN):
            hot = state == "B" and b_temp >= 90 and m % 2 == 0
            samples.append({"utc": iso(block_start(k) + timedelta(minutes=m)), "block": k, "state": state, "holders": 2 if state == "B" else (a2_holders if k == 2 else 1),
                            "temp_c": b_temp if state == "B" and (b_temp < 90 or hot) else 70.0 if state == "B" else 72.0, "cpu_pct": 60.0,
                            "freq_mhz": b_freq if state == "B" else a_freq, "free_commit_gb": b_commit if state == "B" else 65.0})
    (win / "ab-samples.jsonl").write_text("\n".join(json.dumps(s) for s in samples) + "\n", encoding="ascii")
    (win / "ab-receipt.json").write_text(json.dumps({"state": receipt_state, "reason": receipt_reason, "windowStartUtc": iso(T0), "windowEndUtc": iso(block_start(N_BLOCKS)),
                                                     "endedUtc": iso(block_start(N_BLOCKS)), "pollSeconds": 60.0, "blocks": N_BLOCKS}), encoding="ascii")
    (root / name / "event.txt").write_text("0", encoding="ascii")
    return win, hs


def evaluate(root: Path, name: str, win: Path, hs: Path, now=None, extra=()):
    now = now or (block_start(N_BLOCKS) + timedelta(hours=2))
    out = _ps(["-File", str(EVALUATOR), "-WindowDir", str(win), "-HeavySlotDir", str(hs), "-SkipHeadroom", "-EventProbeFile", str(root / name / "event.txt"),
               "-Now", iso(now), *extra])
    assert out.returncode == 0, out.stdout + out.stderr
    return json.loads((win / "ab-verdict.json").read_text(encoding="utf-8")), out.stdout


def test_evaluator_adopts_when_every_threshold_holds_and_prints_them(tmp_path):
    win, hs = build_window(tmp_path, "adopt", dead=2, reaped=1, spill=True)
    v, out = evaluate(tmp_path, "adopt", win, hs)
    assert v["verdict"] == "ADOPT", v
    assert out.startswith("AB_VERDICT ADOPT")
    assert v["thresholds"]["b_wait_p90_max_ratio_of_a"] == 0.75 and v["thresholds"]["min_holders2_minutes"] == 30
    assert v["thresholds"]["holders2_temp_c_p95_max"] == 94 and v["thresholds"]["holders2_freq_p50_min_ratio_of_holders1"] == 0.9
    assert all(c["pass"] for c in v["checks"]) and {c["name"] for c in v["checks"]} >= {"overall_wait_p90_b_vs_a", "build_wait_p90_b_vs_a", "build_hold_p50_b_vs_a",
                                                                                         "holders2_temp_ge90_frac", "holders2_temp_c_p95", "holders2_freq_p50_under_load_vs_holders1", "no_event_2004", "min_free_commit_gb_in_b"}


def test_evaluator_excludes_dead_holders_and_spill_and_counts_them(tmp_path):
    win, hs = build_window(tmp_path, "excl", dead=2, reaped=1, spill=True)
    v, _ = evaluate(tmp_path, "excl", win, hs)
    assert v["dead_holders"]["count"] == 3 and sorted(v["dead_holders"]["tickets"]) == ["dead0", "dead1", "reaped0"]
    assert v["spill"]["count"] == 1 and v["spill"]["tickets"][0]["ticket"] == "spill1"
    assert v["outside_window_or_block"] == 0
    a, b = v["arms"]["A"], v["arms"]["B"]
    # the dead holders' 9999 s / 8888 s waits and the spill ticket would show up in these figures if they leaked in
    assert a["build"]["n"] == 15 and a["build"]["wait_s_p90"] == pct(A_BUILD, 90) == 800
    assert a["pytest"]["n"] == 12 and a["pytest"]["wait_s_p90"] == pct(A_PYTEST, 90)
    assert b["build"]["n"] == 15 and b["build"]["wait_s_p90"] == pct(_scale(A_BUILD, 0.5), 90)
    assert a["overall"]["n"] == 27 and a["overall"]["wait_s_p90"] == pct(A_BUILD + A_PYTEST, 90)
    assert a["overall"]["wait_s_p99"] == pct(A_BUILD + A_PYTEST, 99) and a["overall"]["wait_s_p50"] == pct(A_BUILD + A_PYTEST, 50)
    assert a["build"]["hold_s_p50"] == 60.0 and b["build"]["hold_s_p50"] == 62.0 and a["pytest"]["hold_s_p50"] == 40.0
    assert v["b_pytest"] == {"tickets": 12, "ran_at_slotcount_2": 12}


def test_evaluator_before_the_dead_holder_grace_calls_them_pending_not_dead(tmp_path):
    win, hs = build_window(tmp_path, "early", dead=2)
    v, _ = evaluate(tmp_path, "early", win, hs, now=block_start(N_BLOCKS) + timedelta(minutes=10))
    assert v["window"]["evaluatedEarly"] is True
    assert v["dead_holders"]["count"] == 0 and v["dead_holders"]["pending_before_grace"] == 2


def test_evaluator_rejects_when_waits_do_not_fall(tmp_path):
    win, hs = build_window(tmp_path, "slow", b_build=_scale(A_BUILD, 0.95), b_pytest=_scale(A_PYTEST, 0.95))
    v, _ = evaluate(tmp_path, "slow", win, hs)
    assert v["verdict"] == "REJECT" and "overall_wait_p90_b_vs_a" in v["reason"], v
    assert not next(c for c in v["checks"] if c["name"] == "overall_wait_p90_b_vs_a")["pass"]


def test_evaluator_rejects_when_the_second_slot_runs_hot(tmp_path):
    win, hs = build_window(tmp_path, "hot", b_temp=96.0)
    v, _ = evaluate(tmp_path, "hot", win, hs)
    assert v["verdict"] == "REJECT", v
    assert "holders2_temp_c_p95" in v["reason"] and "holders2_temp_ge90_frac" in v["reason"]
    assert v["samples_by_live_holders"]["holders_2_plus"]["temp_ge90_frac"] == 0.5


def test_evaluator_rejects_when_frequency_collapses_or_builds_slow_down(tmp_path):
    win, hs = build_window(tmp_path, "freq", b_freq=3600.0, b_hold=80.0)
    v, _ = evaluate(tmp_path, "freq", win, hs)
    assert v["verdict"] == "REJECT"
    assert "holders2_freq_p50_under_load_vs_holders1" in v["reason"] and "build_hold_p50_b_vs_a" in v["reason"]


def test_evaluator_rejects_on_low_free_commit_and_on_event_2004(tmp_path):
    win, hs = build_window(tmp_path, "mem", b_commit=9.0)
    v, _ = evaluate(tmp_path, "mem", win, hs)
    assert v["verdict"] == "REJECT" and "min_free_commit_gb_in_b" in v["reason"]
    win, hs = build_window(tmp_path, "ev")
    (tmp_path / "ev" / "event.txt").write_text("2", encoding="ascii")
    v, _ = evaluate(tmp_path, "ev", win, hs)
    assert v["verdict"] == "REJECT" and "no_event_2004" in v["reason"] and v["event_2004"] == 2


def test_evaluator_is_inconclusive_with_too_few_tickets_builds_or_holders2_time(tmp_path):
    win, hs = build_window(tmp_path, "few", a_build=A_BUILD[:4], b_build=_scale(A_BUILD, 0.5)[:4], a_pytest=A_PYTEST[:3], b_pytest=_scale(A_PYTEST, 0.2)[:3])
    v, _ = evaluate(tmp_path, "few", win, hs)
    assert v["verdict"] == "INCONCLUSIVE"
    assert "live closed tickets per arm" in v["reason"] and "builds per arm" in v["reason"]
    # only 25 one-minute holders=2 samples are kept: under the 30 minutes the verdict needs
    win, hs = build_window(tmp_path, "short")
    rows = [json.loads(line) for line in (win / "ab-samples.jsonl").read_text(encoding="utf-8").splitlines()]
    h2 = [r for r in rows if r["holders"] == 2]
    drop = {id(r) for r in h2[25:]}
    kept = [r for r in rows if id(r) not in drop]
    (win / "ab-samples.jsonl").write_text("\n".join(json.dumps(r) for r in kept) + "\n", encoding="ascii")
    v, _ = evaluate(tmp_path, "short", win, hs)
    assert v["verdict"] == "INCONCLUSIVE" and "holders>=2 time" in v["reason"]


def test_evaluator_is_inconclusive_when_the_a_arm_never_queued_or_there_is_no_receipt(tmp_path):
    win, hs = build_window(tmp_path, "noq", a_build=[0] * 15, a_pytest=[0] * 12, b_build=[0] * 15, b_pytest=[0] * 12)
    v, _ = evaluate(tmp_path, "noq", win, hs)
    assert v["verdict"] == "INCONCLUSIVE" and "no queueing" in v["reason"]
    win, hs = build_window(tmp_path, "norcpt")
    # an unfinished window: the receipt is missing, not DONE
    receipt = win / "ab-receipt.json"
    receipt.write_text(json.dumps({"state": "RUNNING"}), encoding="ascii")
    v, _ = evaluate(tmp_path, "norcpt", win, hs)
    assert v["verdict"] == "INCONCLUSIVE" and "receipt state RUNNING" in v["reason"]


def test_evaluator_carries_an_aborted_receipt_through(tmp_path):
    win, hs = build_window(tmp_path, "aborted", receipt_state="ABORTED", receipt_reason="thermal-cap temp>=95C for 61s in 300s")
    v, out = evaluate(tmp_path, "aborted", win, hs)
    assert v["verdict"] == "ABORTED" and v["reason"] == "thermal-cap temp>=95C for 61s in 300s"
    assert out.startswith("AB_VERDICT ABORTED")


def test_evaluator_counts_a_ticket_that_timed_out_waiting_in_its_arms_waits(tmp_path):
    win, hs = build_window(tmp_path, "timeout")
    enq = block_start(2) + timedelta(minutes=5)
    rec = {"ticket": "to1", "label": "mlv:SLOW:build", "class": "shared", "wholeMachine": False, "slotCount": 1, "enqueuedAt": iso7(enq), "waitedMs": 1200000}
    (hs / "receipts" / "to1.json").write_text(json.dumps(rec), encoding="ascii")
    with open(hs / "ledger.jsonl", "a", encoding="ascii") as fh:
        fh.write(json.dumps({"at": iso7(enq + timedelta(seconds=1200)), "event": "tool-exit", "ticket": "to1", "label": "mlv:SLOW:build", "code": 75, "reason": "timed out waiting for the slot"}) + "\n")
    v, _ = evaluate(tmp_path, "timeout", win, hs)
    assert v["arms"]["A"]["timed_out_waiting"] == 1
    assert v["arms"]["A"]["build"]["n"] == 16 and v["arms"]["A"]["build"]["n_closed"] == 15, "a wait that happened counts as a wait, never as a hold"
    assert v["arms"]["A"]["build"]["wait_s_p99"] == 1200.0


def test_the_evaluator_never_writes_under_the_heavy_slot_dir_and_saves_the_headroom_summary(tmp_path):
    win, hs = build_window(tmp_path, "ro")
    fake = tmp_path / "ro" / "headroom.ps1"
    fake.write_text("param([string]$Mode)\nWrite-Output ('{\"mode\":\"' + $Mode + '\"}')\n", encoding="ascii")
    before = sorted((p.name, p.stat().st_size, p.stat().st_mtime_ns) for p in hs.rglob("*") if p.is_file())
    out = _ps(["-File", str(EVALUATOR), "-WindowDir", str(win), "-HeavySlotDir", str(hs), "-HostHeadroomScript", str(fake),
               "-EventProbeFile", str(tmp_path / "ro" / "event.txt"), "-Now", iso(block_start(N_BLOCKS) + timedelta(hours=2))])
    assert out.returncode == 0, out.stderr
    after = sorted((p.name, p.stat().st_size, p.stat().st_mtime_ns) for p in hs.rglob("*") if p.is_file())
    assert before == after
    assert json.loads((win / "ab-headroom-summary.json").read_text(encoding="utf-8")) == {"mode": "Summary"}
    assert (win / "ab-verdict.json").exists()


def test_the_evaluator_waits_for_window_end_plus_the_grace_when_asked(tmp_path):
    win, hs = build_window(tmp_path, "grace", dead=1)
    receipt_path = win / "ab-receipt.json"
    receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
    receipt["endedUtc"] = iso(datetime.now(UTC))   # the window "ended" just now: the hub arms the evaluator from this receipt
    receipt_path.write_text(json.dumps(receipt), encoding="ascii")
    started = time.monotonic()
    out = _ps(["-File", str(EVALUATOR), "-WindowDir", str(win), "-HeavySlotDir", str(hs), "-SkipHeadroom", "-EventProbeFile", str(tmp_path / "grace" / "event.txt"),
               "-WaitForGrace", "-DeadGraceMinutes", "0.04"])
    assert out.returncode == 0, out.stderr
    assert time.monotonic() - started >= 2.0, "it must sit out the 0.04 min (2.4 s) grace before judging"
    v = json.loads((win / "ab-verdict.json").read_text(encoding="utf-8"))
    assert v["window"]["evaluatedEarly"] is False
    assert v["dead_holders"]["count"] == 1 and v["dead_holders"]["pending_before_grace"] == 0


# ---------------------------------------------------------------------------------------------------------------------------
# adversary pass r1 (b0b10c03): one test per finding, fed the finding's own input
# ---------------------------------------------------------------------------------------------------------------------------
def ticks_to_iso(ticks: int) -> str:
    dt = datetime(1, 1, 1) + timedelta(microseconds=ticks // 10)
    return f"{dt:%Y-%m-%dT%H:%M:%S}.{ticks % 10_000_000:07d}Z"


def _add_ticket(hs: Path, tid: str, label: str, enq: datetime, adm: datetime, fin: datetime, exit_at: datetime = None):
    rec = {"ticket": tid, "label": label, "class": "shared", "wholeMachine": False, "slotCount": 1, "slots": [0], "enqueuedAt": iso7(enq), "admittedAt": iso7(adm),
           "finishedAt": iso7(fin), "waitedMs": int((adm - enq).total_seconds() * 1000), "exit": {"source": "child", "code": 0}}
    (hs / "receipts" / f"{tid}.json").write_text(json.dumps(rec), encoding="ascii")
    with open(hs / "ledger.jsonl", "a", encoding="ascii") as fh:
        fh.write(json.dumps({"at": iso7(adm), "event": "admit", "ticket": tid, "label": label, "class": "shared"}) + "\n")
        fh.write(json.dumps({"at": iso7(exit_at or fin), "event": "exit", "ticket": tid, "label": label, "source": "child", "code": 0}) + "\n")


def test_A1_the_driver_refuses_a_window_dir_that_already_holds_a_window(tmp_path, me):
    w = World(tmp_path, "reused", me)
    try:
        w.window.mkdir()
        old = w.window / "ab-blocks.jsonl"
        old.write_text(json.dumps({"block": 0, "state": "A", "startUtc": iso(T0), "endUtc": iso(block_start(1)), "windowStartUtc": iso(T0), "windowEndUtc": iso(block_start(6))}) + "\n", encoding="ascii")
        before = old.read_bytes()
        w.switch.write_text(json.dumps(switch_doc(me)), encoding="ascii")
        out = subprocess.run(w.args(0.05, 0.05), capture_output=True, text=True, timeout=120)
        assert out.returncode == 2 and "AB_REFUSED reason=window-dir-used" in out.stdout, out.stdout + out.stderr
        assert old.read_bytes() == before and not (w.window / "ab-samples.jsonl").exists() and not (w.window / "ab-receipt.json").exists()
        assert _reader_counts(tmp_path, w.switch) == 1
    finally:
        w.close()


def test_A1_the_evaluator_does_not_mix_two_windows_found_in_one_dir(tmp_path):
    win, hs = build_window(tmp_path, "mixed")
    later = T0 + timedelta(hours=10)
    rows = [{"utc": iso(later + timedelta(minutes=30 * k)), "block": k, "state": "AB"[k % 2], "count": 1 + k % 2, "startUtc": iso(later + timedelta(minutes=30 * k)),
             "endUtc": iso(later + timedelta(minutes=30 * (k + 1))), "windowStartUtc": iso(later), "windowEndUtc": iso(later + timedelta(hours=3))} for k in range(6)]
    with open(win / "ab-blocks.jsonl", "a", encoding="ascii") as fh:
        fh.write("\n".join(json.dumps(r) for r in rows) + "\n")
    receipt = json.loads((win / "ab-receipt.json").read_text(encoding="utf-8"))
    receipt.update({"windowStartUtc": iso(later), "windowEndUtc": iso(later + timedelta(hours=3)), "endedUtc": iso(later + timedelta(hours=3))})
    (win / "ab-receipt.json").write_text(json.dumps(receipt), encoding="ascii")
    v, _ = evaluate(tmp_path, "mixed", win, hs, now=later + timedelta(hours=6))
    assert v["verdict"] == "INCONCLUSIVE" and "2 windows" in v["reason"], v


def test_A1_a_receipt_from_another_window_is_not_accepted(tmp_path):
    win, hs = build_window(tmp_path, "otherreceipt")
    receipt = json.loads((win / "ab-receipt.json").read_text(encoding="utf-8"))
    receipt["windowStartUtc"] = iso(T0 + timedelta(days=1))
    (win / "ab-receipt.json").write_text(json.dumps(receipt), encoding="ascii")
    v, _ = evaluate(tmp_path, "otherreceipt", win, hs)
    assert v["verdict"] == "INCONCLUSIVE" and "another window" in v["reason"], v


def test_A2_an_exit_after_window_end_plus_grace_is_still_a_dead_holder(tmp_path):
    win, hs = build_window(tmp_path, "late")
    end = block_start(N_BLOCKS)
    _add_ticket(hs, "late1", "mlv:LATE:build", end - timedelta(minutes=5), end - timedelta(minutes=1), end + timedelta(minutes=90, seconds=1))
    v, _ = evaluate(tmp_path, "late", win, hs, now=end + timedelta(hours=2))
    assert v["dead_holders"]["count"] == 1 and v["dead_holders"]["tickets"] == ["late1"], v["dead_holders"]
    assert v["arms"]["B"]["build"]["n_closed"] == 15, "the late exit must not enter the statistics"
    # an exit INSIDE the grace is an ordinary closed ticket
    win, hs = build_window(tmp_path, "intime")
    _add_ticket(hs, "late2", "mlv:LATE:build", end - timedelta(minutes=5), end - timedelta(minutes=1), end + timedelta(minutes=89))
    v, _ = evaluate(tmp_path, "intime", win, hs, now=end + timedelta(hours=2))
    assert v["dead_holders"]["count"] == 0 and v["arms"]["B"]["build"]["n_closed"] == 16


def test_A3_an_unreadable_event_probe_makes_the_evaluator_inconclusive_never_adopt(tmp_path):
    win, hs = build_window(tmp_path, "evbad")
    (tmp_path / "evbad" / "event.txt").write_text("not-a-number", encoding="ascii")
    v, _ = evaluate(tmp_path, "evbad", win, hs)
    assert v["verdict"] == "INCONCLUSIVE" and "event" in v["reason"].lower() and v["event_2004"] is None, v
    missing = tmp_path / "evbad" / "no-such-event-file.txt"
    out = _ps(["-File", str(EVALUATOR), "-WindowDir", str(win), "-HeavySlotDir", str(hs), "-SkipHeadroom", "-EventProbeFile", str(missing), "-Now", iso(block_start(N_BLOCKS) + timedelta(hours=2))])
    assert out.returncode == 0 and json.loads((win / "ab-verdict.json").read_text(encoding="utf-8"))["verdict"] == "INCONCLUSIVE"


def test_A6_waits_frequency_and_temperature_are_logged_per_hold_and_split_by_live_holders(tmp_path):
    win, hs = build_window(tmp_path, "perhold", a2_holders=2)
    v, _ = evaluate(tmp_path, "perhold", win, hs)
    split = v["holds_by_holders"]
    # A block 2 carries holders=2 samples: its 9 tickets (5 builds + 4 pytest) overlapped; the other 18 A tickets ran alone; every B ticket overlapped
    assert split["A"]["holders_2_plus"]["n"] == 9 and split["A"]["holders_1"]["n"] == 18, split["A"]
    assert split["B"]["holders_2_plus"]["n"] == 27 and split["B"]["holders_1"]["n"] == 0
    for arm in ("A", "B"):
        for key in ("holders_1", "holders_2_plus"):
            cohort = split[arm][key]
            if cohort["n"]:
                for stat in ("wait_s_p50", "wait_s_p90", "wait_s_p99", "hold_s_p50", "hold_temp_c_max_p95", "hold_freq_mhz_p50"):
                    assert cohort[stat] is not None, (arm, key, stat)
    assert split["B"]["holders_2_plus"]["hold_freq_mhz_p50"] == 4400.0 and split["A"]["holders_1"]["hold_freq_mhz_p50"] == 4500.0
    rows = [json.loads(line) for line in (win / "ab-holds.jsonl").read_text(encoding="utf-8").splitlines()]
    assert len(rows) == 54 and {r["arm"] for r in rows} == {"A", "B"}
    for key in ("ticket", "label", "class", "arm", "block", "wait_s", "hold_s", "holders_peak", "temp_c_max", "freq_mhz_p50"):
        assert key in rows[0], key
    assert sum(1 for r in rows if r["holders_peak"] >= 2) == 36


def test_A7_a_second_holder_seen_only_at_alternate_polls_does_not_count_as_sustained_overlap(tmp_path, me):
    w = World(tmp_path, "alternate", me)
    try:
        w.feed.temp = 91.0
        w.add_holder("h0", 0)
        second = w.hs / "held" / "h1.json"
        aside = w.root / "h1.aside"
        w.add_holder("h1", 1)
        os.replace(second, aside)
        proc = w.start(0.2, 0.2, ["-WarmWindowSeconds", "2", "-WarmFraction", "0.3"])
        seen = 0
        present = False
        end = time.monotonic() + 60
        while time.monotonic() < end and proc.poll() is None:
            n = len(w.samples())
            if n > seen:
                seen = n
                present = not present
                if present:
                    os.replace(aside, second)
                else:
                    os.replace(second, aside)
            if seen >= 26:
                break
            time.sleep(0.02)
        (w.window / "ab-stop").write_text("stop", encoding="ascii")
        assert proc.wait(timeout=60) == 3
        receipt = w.receipt()
        counts = {s["holders"] for s in w.samples()}
        assert counts == {1, 2}, "the scenario must really alternate"
        assert receipt["reason"].startswith("stop-file"), f"overlap seen at alternate polls was counted as sustained: {receipt['reason']}"
    finally:
        w.close()


def test_A8_a_held_record_whose_pid_start_is_a_fraction_of_a_second_off_is_not_a_holder(tmp_path, me):
    w = World(tmp_path, "pidreuse", me)
    try:
        w.add_holder("stale", 0, cls="exclusive", whole=True)
        rec_path = w.hs / "held" / "stale.json"
        rec = json.loads(rec_path.read_text(encoding="ascii"))
        rec["pidStart"] = ticks_to_iso(me["ticks"] + 5_000_000)   # the reused pid started half a second after the record says
        rec_path.write_text(json.dumps(rec), encoding="ascii")
        proc = w.start(0.2, 0.2)
        assert _wait(lambda: len(w.samples()) >= 6, 60), w.text()
        (w.window / "ab-stop").write_text("stop", encoding="ascii")
        assert proc.wait(timeout=60) == 3
        assert w.receipt()["reason"].startswith("stop-file"), w.receipt()
        assert {s["holders"] for s in w.samples()} == {0}
        # the same record with the EXACT start is a live exclusive holder and aborts
        w2 = World(tmp_path, "pidexact", me)
        try:
            w2.add_holder("live", 0, cls="exclusive", whole=True)
            out = subprocess.run(w2.args(0.2, 0.2), capture_output=True, text=True, timeout=120)
            assert out.returncode == 3 and "AB_ABORT reason=exclusive-admit" in out.stdout, out.stdout + out.stderr
        finally:
            w2.close()
    finally:
        w.close()


def test_A9_a_final_revert_that_fails_is_never_recorded_as_reverted(tmp_path, me):
    w = World(tmp_path, "revertfail", me)
    holder = None
    try:
        proc = w.start(0.012, 0.1, ["-SwitchRetrySeconds", "1"])   # a short retry budget: this test holds the file for good
        assert _wait(lambda: (w.switch_doc() or {}).get("state") == "B", 60), w.text()
        holder = open(w.switch, "rb")   # read-shared, not delete-shared: the atomic replace over it cannot succeed
        code = proc.wait(timeout=90)
        receipt = w.receipt()
        text = w.text()
        holder.close()
        holder = None
        assert code == 4, (code, text)
        assert receipt["state"] == "ABORTED" and receipt["switchFinal"] == "REVERT_FAILED" and "revert-failed" in receipt["reason"], receipt
        assert "AB_REVERT_FAILED" in text
        doc = w.switch_doc()
        assert doc["count"] == 2 and doc["state"] == "B", "the test really did block the rewrite"
        assert _reader_counts(tmp_path, w.switch) == 1, "a driver that has exited can never leave the reader at 2"
    finally:
        if holder:
            holder.close()
        w.close()


def test_A10_a_blocks_file_with_no_usable_row_returns_the_typed_no_input_exit(tmp_path):
    win, hs = build_window(tmp_path, "noinput")
    (win / "ab-blocks.jsonl").write_text("{}\n", encoding="ascii")
    out = _ps(["-File", str(EVALUATOR), "-WindowDir", str(win), "-HeavySlotDir", str(hs), "-SkipHeadroom", "-EventProbeFile", str(tmp_path / "noinput" / "event.txt")])
    assert out.returncode == 2 and "AB_EVAL_NO_INPUT" in out.stdout, out.stdout + out.stderr


def test_a_reader_that_keeps_opening_the_switch_never_ends_the_window(tmp_path, me):
    """The driver's atomic rewrite must survive a reader that has the file open without delete sharing (Python's open does not share delete)."""
    w = World(tmp_path, "busyreader", me)
    stop = threading.Event()
    reads = [0]

    def hammer():
        while not stop.is_set():
            try:
                with open(w.switch, "rb") as fh:
                    fh.read()
                reads[0] += 1
            except OSError:
                pass

    thread = threading.Thread(target=hammer, daemon=True)
    try:
        proc = w.start(0.01, 0.07)     # 36 s window, 4.2 s blocks: 8 rewrites while the reader hammers the file
        assert _wait(lambda: w.switch.exists(), 60)
        thread.start()
        code = proc.wait(timeout=120)
        stop.set()
        thread.join(timeout=5)
        assert code == 0, w.text()
        assert w.receipt()["state"] == "DONE" and w.receipt()["switchFinal"] == "REVERTED"
        assert reads[0] > 100, "the reader must really have been busy"
    finally:
        stop.set()
        w.close()


# ---------------------------------------------------------------------------------------------------------------------------
# adversary pass r2 (cdb24411): one test per finding, fed the finding's own input
# ---------------------------------------------------------------------------------------------------------------------------
def _append_sample(win: Path, row: dict):
    with open(win / "ab-samples.jsonl", "a", encoding="ascii") as fh:
        fh.write(json.dumps(row) + "\n")


def test_r2_A1_a_receipt_that_closed_after_the_grace_is_dead_even_without_a_ledger_admit_row(tmp_path):
    win, hs = build_window(tmp_path, "norow")
    end = block_start(N_BLOCKS)
    rec = {"ticket": "late1", "label": "mlv:LATE:build", "class": "shared", "wholeMachine": False, "slotCount": 1, "slots": [0], "enqueuedAt": iso7(end - timedelta(minutes=5)),
           "admittedAt": iso7(end - timedelta(minutes=1)), "finishedAt": iso7(end + timedelta(minutes=90, seconds=1)), "waitedMs": 240000, "exit": {"source": "child", "code": 0}}
    (hs / "receipts" / "late1.json").write_text(json.dumps(rec), encoding="ascii")    # no admit and no exit row for it in the ledger at all
    v, _ = evaluate(tmp_path, "norow", win, hs, now=end + timedelta(hours=2))
    assert v["dead_holders"]["count"] == 1 and v["dead_holders"]["tickets"] == ["late1"], v["dead_holders"]
    assert v["arms"]["B"]["build"]["n_closed"] == 15
    assert not any(json.loads(line)["ticket"] == "late1" for line in (win / "ab-holds.jsonl").read_text(encoding="utf-8").splitlines())


def test_r2_A2_the_blocks_log_is_the_state_really_applied_when_the_host_is_slow(tmp_path, me):
    # CI run 51334939503: a slow runner put 0.465 s between a row's two stamps and a 0.3 s bound turned it red. Judged by ORDER only:
    # the driver is one thread, so how long any step takes changes no order below (CLOCK_STEP covers a clock stepped back).
    w = World(tmp_path, "slowhost", me)
    proc = too_slow = None
    try:
        # The window runs until the rows are there and the test then stops it, so no pause of the host can leave too few. The window (1 h)
        # outlasts every limit of this test: the rows (300 s from the launch) and the exit (120 s from the stop).
        attempts_file = w.root / "attempts.jsonl"
        proc = w.start(SLOW_HOST["hours"], SLOW_HOST["block_minutes"], ["-ProbeDelaySeconds", str(SLOW_HOST["probe"]),
                       "-PostSwitchDelaySeconds", str(SLOW_HOST["post"]), "-SwitchAttemptsFile", str(attempts_file)])
        finding, told = _await_second_row(w, proc)
        if finding == "host-too-slow":
            too_slow = told
            pytest.skip(f"HOST_TOO_SLOW: {told}")
        assert finding in ("rows", "ended"), told    # not: a feed that stands still, or a second poll without a second row
        (w.window / "ab-stop").write_text("stop", encoding="ascii")
        assert proc.wait(timeout=120) == 3 and w.receipt()["reason"] == "stop-file", w.text()
        _assert_slow_host(w.blocks(), w.samples(), _switch_attempts(attempts_file, w.receipt()["driverPid"]))
    finally:
        code = _stop_and_close(w, proc)
        # nobody asked this child to end, so any exit code found here is a fault and not a slow host: this failure replaces the skip
        assert too_slow is None or code is None, f"the child ended by itself with exit code {code}: {too_slow}: {w.text()}"


def _stop_and_close(w, proc):
    """Ends a child that still runs and closes the fixture, also when the kill throws. Returns the exit code of a child found ended."""
    try:
        code = proc.poll() if proc else None
        if proc and code is None:
            proc.kill()
            code = proc.returncode     # still None when the kill ended it; set when Popen.kill found it already ended and killed nothing
        return code
    finally:
        w.close()


# 4.2 s blocks, every poll stalls 5 s, longer than a block: block 1 was SCHEDULED before the poll of block 0 that it is APPLIED after, so a
# log that copies the schedule is red. Each row is built 0.2 s after its switch write returned. One row after the first shows that point.
SLOW_HOST = {"hours": 1.0, "block_minutes": 0.07, "probe": 5.0, "post": 0.2}
SLOW_HOST_ROWS = 2
SLOW_HOST_LIMIT = 300     # seconds: a guard against a hang, never a judgement of the driver's speed
SLOW_HOST_STILL = 30      # seconds without a new feed row (one is due every 0.2 s) after which the feed stands still


def _record(line: str):
    """The JSON object a log line holds, or None."""
    try:
        record = json.loads(line)
    except ValueError:
        return None
    return record if isinstance(record, dict) else None


def _is_stamp(text) -> bool:
    """`text` is a stamp in the driver's form."""
    try:
        _parse_iso(text)
    except (AssertionError, TypeError, ValueError):
        return False
    return True


def _is_arm_of(record, block) -> bool:
    """The record's arm (and its count, where it has one) is the one the schedule wants for `block`."""
    return record.get("state") == "AB"[block % 2] and ("count" not in record or (type(record["count"]) is int and record["count"] == 1 + block % 2))


def _left_by_a_fault(w, samples, rows):
    """The first thing the driver has left behind that a healthy driver short of its second row does not leave, or None. A healthy one has
    printed only AB_DRIVER and AB_BLOCK lines, has no receipt, has a switch (when one can be read) whose arm and count are its own block's,
    and its logs hold whole records: each row its block's arm, count and stamps in their order, each poll the block of a row, that block's
    arm and a stamp.
    samples and rows are the complete lines of the two logs, the samples read first."""
    for line in w.text().splitlines():
        if line.strip() and not line.startswith(("AB_DRIVER ", "AB_BLOCK ")):
            return f"it said {line!r}"
    if (w.window / "ab-receipt.json").exists():
        return "it wrote its receipt"
    switch = w.switch_doc()
    if switch is not None and not (type(switch.get("block")) is int and "count" in switch and _is_arm_of(switch, switch["block"])):
        return f"its switch is not one of a running window: {switch}"     # REVERTED is no block's arm
    blocks = set()
    for line in rows:
        row = _record(line) or {}
        block = row.get("block")
        stamps = ("utc", "startUtc", "switchWrittenUtc", "scheduledStartUtc", "windowStartUtc")
        if not (type(block) is int and "count" in row and _is_arm_of(row, block) and all(_is_stamp(row.get(name)) for name in stamps)):
            return f"its blocks log holds a bad row: {line}"
        try:
            _assert_row_stamps(row)
        except AssertionError as told:
            return f"its blocks log holds a bad row: {told}"
        blocks.add(block)
    for line in samples:
        poll = _record(line) or {}
        block = poll.get("block")
        if not (type(block) is int and block in blocks and _is_arm_of(poll, block) and _is_stamp(poll.get("utc"))):
            return f"its samples log holds a bad poll, or one of a block without a row: {line}"
    return None


def _await_second_row(w, proc):
    """Waits for the child, not for a stopwatch, and only observes: the caller judges. Returns (finding, text). The finding is "rows" (the
    second row is in the blocks log), "ended" (the child has ended), "polled-on" (a second poll without a second row), and at
    SLOW_HOST_LIMIT one of "feed-still", "fault-left" (_left_by_a_fault) or "host-too-slow" (alive on a moving feed with nothing left behind
    but what a healthy driver leaves, which includes a child that stopped polling: the text counts its polls and gives the age of the last
    one). What one look reads counts, when ever the look began or ended: the rows are judged afterwards, by their own stamps. The last three
    findings come only from a look that STARTED at or after the limit, so no read they rest on is older than the limit; their ages are
    counted back from that start. A look reads what excuses the driver (the feed) first and what speaks against it after that, the child's
    status last. What comes after its own read in that last look is not seen here."""
    began = time.monotonic()
    polls_before, polled = 0, began
    while True:
        now = time.monotonic()     # the look's own clock value, taken before its first read
        moved = w.feed_moved_at()     # the writer's own stamp: a change seen late is not a late change
        samples = w.sample_lines()
        polls = len(samples)
        if polls != polls_before:
            polls_before, polled = polls, time.monotonic()     # first seen: taken after that read returned and before the next one
        # polls before rows: the driver writes a block's row before the sample of the poll that applied it, so the rows read are no older
        applied = w.row_lines()
        rows = len(applied)
        left = _left_by_a_fault(w, samples, applied) if now - began >= SLOW_HOST_LIMIT else None
        ended = proc.poll() is not None
        if rows >= SLOW_HOST_ROWS:
            return "rows", w.text()
        if ended:
            return "ended", w.text()
        # each poll outlasts a block (the probe delay is longer), so a second poll without a second row is a driver that does not write it
        if polls >= SLOW_HOST_ROWS:
            return "polled-on", f"the driver polled {polls} times and wrote {rows} row(s): {w.text()}"
        if now - began >= SLOW_HOST_LIMIT:
            last = f"the last poll first seen {max(0.0, now - polled):.3f} s before" if polls else "no poll seen"
            still = max(0.0, now - moved)
            seen = f"{rows} row(s) seen in {now - began:.3f} s, {polls} poll(s), the feed last moved {still:.3f} s before, {last}"
            if still >= SLOW_HOST_STILL:
                return "feed-still", f"the driver is alive and its feed stands still: {seen}: {w.text()}"
            if left:
                return "fault-left", f"the driver is alive and {left}: {seen}: {w.text()}"
            return "host-too-slow", seen
        time.sleep(0.05)


class _Clock:
    """The module's `time` for one test: a clock in whole milliseconds that only sleeps and looks move, so no wait is real. `woke` is when
    the last sleep ended, which is where the look after it starts."""

    def __init__(self, stop_at=None):
        self.ms, self.woke, self.stop_at = 0, 0, stop_at

    def monotonic(self):
        return self.ms / 1000

    def sleep(self, seconds):
        to = self.ms + round(seconds * 1000)
        self.ms = self.woke = self.stop_at if self.stop_at is not None and self.ms < self.stop_at < to else to


class _SlowDriver:
    """The World of the slow-host test and its driver process, in memory. The driver has one row and one poll from the start; the second row
    is there from `second_ms` on (None: never). `first_poll_ms` delays the first poll, `polls_ms` makes it poll on, `ends_ms` ends it,
    `look_ms` is the time the samples read of every look takes. In the look that starts where the clock was told to stop, ONE read is late:
    `late` names it and the time it returns ("status" has read its value before the delay, the others read theirs after it).
    `first_seen` is when a look first read a poll. `aborts_ms` is when it prints an abort line while it stays alive."""

    returncode = None

    def __init__(self, root: Path, clock: _Clock, second_ms=None, polls_ms=None, feed_stops_ms=None, ends_ms=None, look_ms=0, first_poll_ms=0,
                 late=("samples", 300_010), aborts_ms=None):
        self.root, self.window, self.clock = root, root / "window", clock
        self.aborts_ms = aborts_ms
        self.window.mkdir(parents=True)
        self.second_ms, self.polls_ms, self.feed_stops_ms, self.ends_ms, self.look_ms = second_ms, polls_ms, feed_stops_ms, ends_ms, look_ms
        self.first_poll_ms, self.late = first_poll_ms, late
        self.first_seen = None

    def start(self, hours, block_minutes, extra=(), poll=POLL):
        return self

    def poll(self):
        code = 1 if self.ends_ms is not None and self.clock.ms >= self.ends_ms else None
        self._delay("status")
        return code

    def wait(self, timeout=None):
        mine = self.receipt()["driverPid"]
        lines = "".join(json.dumps({**_attempt(block, at), "driverPid": mine}) + "\n" for block, at in ((0, 0.010), (1, 5.500)))
        (self.root / "attempts.jsonl").write_bytes(lines.encode("ascii"))    # LF line ends, as the driver writes
        return self.poll() or 3

    def kill(self):
        pass

    def close(self):
        pass

    def _rows(self):
        return 2 if self.second_ms is not None and self.clock.ms >= self.second_ms else 1

    def _delay(self, read):
        if self.clock.stop_at is not None and self.clock.ms == self.clock.stop_at and read == self.late[0]:
            self.clock.ms = self.late[1]

    def text(self):
        aborted = self.aborts_ms is not None and self.clock.ms >= self.aborts_ms
        return "AB_BLOCK \n" * self._rows() + ("AB_ABORT reason=driver-exception: made\n" if aborted else "")

    def switch_doc(self):
        return None

    def row_lines(self):
        self._delay("rows")
        return [json.dumps(row) for row in self.blocks()]

    def blocks(self):
        return [_log_row(0, 0.010), _log_row(1, 5.500)][:self._rows()]

    def samples(self):
        return [json.loads(line) for line in self.sample_lines()]

    def sample_lines(self):
        self.clock.ms += self.look_ms
        self._delay("samples")
        polls = 1 if self.polls_ms is None else 1 + self.clock.ms // self.polls_ms
        if self.clock.ms < self.first_poll_ms:
            polls = 0
        if polls and self.first_seen is None:
            self.first_seen = self.clock.ms
        return [json.dumps({"block": 0, "state": "A", "utc": iso(T0 + timedelta(seconds=5.200))})] * polls

    def feed_moved_at(self):
        self._delay("feed")
        return (self.clock.ms if self.feed_stops_ms is None else min(self.clock.ms, self.feed_stops_ms)) / 1000

    def receipt(self):
        return {"reason": "stop-file", "driverPid": 4242}


def _live_row(tmp_path, monkeypatch, stop_at=None, **driver):
    """The slow-host test itself, run on a driver in memory and the test's own clock."""
    clock = _Clock(stop_at)
    fake = _SlowDriver(tmp_path / uuid.uuid4().hex[:8], clock, **driver)
    monkeypatch.setattr(sys.modules[__name__], "time", clock)
    monkeypatch.setattr(sys.modules[__name__], "World", lambda *_args, **_kw: fake)
    test_r2_A2_the_blocks_log_is_the_state_really_applied_when_the_host_is_slow(tmp_path, None)


def _live_row_that_may_not_skip(tmp_path, monkeypatch, **driver):
    """_live_row for a driver that has to pass or fail. A skip raised inside it would only mark the calling test skipped, which CI counts as
    green, so a wait that skips a fault (or a row it saw) again would turn no run red."""
    try:
        _live_row(tmp_path, monkeypatch, **driver)
    except pytest.skip.Exception as skipped:
        pytest.fail(f"skipped, but this driver has to pass or fail: {skipped}")


@pytest.mark.parametrize("second_ms,stop_at", [(299_950, None), (300_000, None), (300_010, 299_990)])
def test_a_second_row_seen_by_a_look_that_reaches_the_limit_is_an_observation(tmp_path, monkeypatch, second_ms, stop_at):
    # sol r8: the last case is a look that starts at 299.990 s and ends at 300.010 s with the second row
    _live_row_that_may_not_skip(tmp_path, monkeypatch, second_ms=second_ms, stop_at=stop_at)


def test_a_second_row_after_the_limit_on_a_moving_feed_is_a_host_too_slow_and_not_a_failure(tmp_path, monkeypatch):
    # sol r8 TB-01: one row, and the second first visible at 300.001 s. It failed the test and killed a healthy driver.
    with pytest.raises(pytest.skip.Exception) as skipped:
        _live_row(tmp_path, monkeypatch, second_ms=300_001)
    assert str(skipped.value) == ("HOST_TOO_SLOW: 1 row(s) seen in 300.000 s, 1 poll(s), the feed last moved 0.000 s before, "
                                  "the last poll first seen 300.000 s before")


@pytest.mark.parametrize("first_poll_ms,told", [
    (20_000, "1 poll(s), the feed last moved 0.000 s before, the last poll first seen 280.000 s before"),
    (600_000, "0 poll(s), the feed last moved 0.000 s before, no poll seen"),
])
def test_a_child_that_stopped_polling_on_a_moving_feed_is_skipped_with_its_polls_and_the_age_of_the_last(tmp_path, monkeypatch,
                                                                                                      first_poll_ms, told):
    # it looks the same as a slow host at the limit, so the skip must leave the trace
    with pytest.raises(pytest.skip.Exception) as skipped:
        _live_row(tmp_path, monkeypatch, first_poll_ms=first_poll_ms)
    assert told in str(skipped.value), str(skipped.value)


@pytest.mark.parametrize("driver,told", [
    ({"polls_ms": 5_000}, "polled 2 times and wrote 1 row"),       # it goes on polling and never writes the second row
    ({"feed_stops_ms": 10_000}, "its feed stands still"),          # alive, and nothing moves
    ({"ends_ms": 60_000}, "AB_BLOCK"),                             # it ends by itself: the exit code and the reason are judged
])
def test_a_driver_that_never_writes_a_second_row_still_fails(tmp_path, monkeypatch, driver, told):
    with pytest.raises(AssertionError, match=told):
        _live_row_that_may_not_skip(tmp_path, monkeypatch, **driver)


def test_the_wait_for_the_second_row_fails_no_slow_driver_and_passes_no_still_feed_wherever_the_row_and_the_looks_fall(tmp_path, monkeypatch):
    def outcome(**driver):
        clock = _Clock()
        fake = _SlowDriver(tmp_path / uuid.uuid4().hex[:8], clock, **driver)
        monkeypatch.setattr(sys.modules[__name__], "time", clock)
        finding, told = _await_second_row(fake, fake)
        # each finding holds what it names, and its text says so
        assert finding != "rows" or fake._rows() == 2, told
        assert finding != "polled-on" or "polled 2 times and wrote 1 row" in told, told
        assert finding != "feed-still" or "its feed stands still" in told, told
        assert finding != "host-too-slow" or clock.ms >= SLOW_HOST_LIMIT * 1000, clock.ms
        return {"rows": "row", "ended": "ended", "polled-on": "fail", "feed-still": "fail", "host-too-slow": "skip"}[finding]

    # a healthy driver: whenever its row comes and however long one look takes, never a failure; up to the limit always the row
    for second in (0, 5_000, 150_000, 299_949, 299_950, 299_951, 299_999, 300_000, 300_001, 300_049, 300_050, 330_000, 600_000, None):
        for look in (0, 20, 5_000, 40_000, 400_000):
            got = outcome(second_ms=second, look_ms=look)
            assert got == "row" if second is not None and second <= 300_000 else got in ("row", "skip"), (second, look, got)
    # a feed that stopped: a failure from SLOW_HOST_STILL before the limit on
    for stops, want in ((0, "fail"), (100_000, "fail"), (269_800, "fail"), (270_000, "fail"), (270_200, "skip"), (299_800, "skip")):
        assert outcome(feed_stops_ms=stops) == want, stops
    for every in (50, 5_000, 150_000, 299_000):
        assert outcome(polls_ms=every) == "fail", every
    for ends in (0, 60_000, 299_950, 300_000):
        assert outcome(ends_ms=ends) == "ended", ends


@pytest.mark.parametrize("driver,told", [
    ({"feed_stops_ms": 285_000, "look_ms": 40_000}, "its feed stands still"),     # sol r10: stopped before the look that sees the last row of it
])
def test_a_feed_that_stopped_is_not_credited_as_moving_when_a_long_look_first_sees_it(tmp_path, monkeypatch, driver, told):
    with pytest.raises(AssertionError, match=told):
        _live_row_that_may_not_skip(tmp_path, monkeypatch, **driver)


# sol r10 and r12: a look starts at 299.990 s (one before the deciding look) or at 300.000 s (the deciding look), its feed read returns at
# 300.010 s, and the fault is at 300.001 s
@pytest.mark.parametrize("start", [299_990, 300_000])
@pytest.mark.parametrize("driver,told", [
    ({"ends_ms": 300_001}, "AB_BLOCK"),
    ({"polls_ms": 300_001}, "polled 2 times and wrote 1 row"),
])
def test_a_fault_that_arrives_while_a_look_waits_for_the_feed_is_not_skipped(tmp_path, monkeypatch, driver, told, start):
    with pytest.raises(AssertionError, match=told):
        _live_row_that_may_not_skip(tmp_path, monkeypatch, stop_at=start, late=("feed", 300_010), **driver)


def test_an_exit_code_that_the_cleanup_finds_turns_the_skip_into_a_failure(tmp_path, monkeypatch):
    # sol r12: the status read says "alive" at 300.000 s, the child ends with code 1 at 300.001 s, and the cleanup asks again at 300.010 s
    with pytest.raises(AssertionError, match="the child ended by itself with exit code 1: 1 row"):
        _live_row_that_may_not_skip(tmp_path, monkeypatch, stop_at=300_000, late=("status", 300_010), ends_ms=300_001)


def test_a_kill_that_throws_still_closes_the_feed(tmp_path, monkeypatch):
    closed = []

    def no_kill(_self):
        raise OSError("the kill was refused")

    monkeypatch.setattr(_SlowDriver, "kill", no_kill)
    monkeypatch.setattr(_SlowDriver, "close", lambda _self: closed.append(True))
    with pytest.raises(OSError, match="the kill was refused"):
        _live_row(tmp_path, monkeypatch)
    assert closed == [True]


def test_an_exit_that_the_kill_itself_finds_turns_the_skip_into_a_failure(tmp_path, monkeypatch):
    # sol r13: the cleanup's status read says "alive", the child exits 3, Windows refuses the terminate and Popen.kill records the code. The
    # kill here is Popen's own; only the two process calls under it are replaced.
    def denied(_handle, _code):
        raise PermissionError(5, "access is denied")

    monkeypatch.setattr(subprocess, "_winapi", SimpleNamespace(TerminateProcess=denied, GetExitCodeProcess=lambda _h: 3, STILL_ACTIVE=259))
    monkeypatch.setattr(_SlowDriver, "kill", subprocess.Popen.terminate)
    monkeypatch.setattr(_SlowDriver, "_handle", 0, raising=False)
    with pytest.raises(AssertionError, match="the child ended by itself with exit code 3"):
        _live_row_that_may_not_skip(tmp_path, monkeypatch)


def _says(line):
    return lambda self: "AB_BLOCK \n" * self._rows() + line + "\n"


def _writes_its_receipt(self, *_args, **_kw):
    (self.window / "ab-receipt.json").write_text("{}", encoding="ascii")
    return self


def _made_poll(block):
    """A whole line of the samples log, of `block` and its arm."""
    return json.dumps({"block": block, "state": "AB"[block % 2], "utc": iso(T0 + timedelta(seconds=5.200))})


# name: what one driver at the limit has left behind (one row and one poll otherwise), each a fault a healthy driver does not leave
FAULTS_LEFT = {
    "abort-line": {"text": _says("AB_ABORT reason=driver-exception: sample write failed")},
    "refusal": {"text": lambda self: "AB_REFUSED reason=preflight-failed\n", "row_lines": lambda self: [], "sample_lines": lambda self: []},
    "receipt-failed": {"text": _says("AB_RECEIPT_FAILED the disk is gone")},
    "revert-failed": {"text": _says("AB_REVERT_FAILED a reader holds the switch")},
    "stderr-line": {"text": _says("Write-Error: something broke")},
    "receipt-file": {"start": _writes_its_receipt},
    "reverted-switch": {"switch_doc": lambda self: {"state": "REVERTED", "count": 1, "block": 0}},
    "broken-second-sample": {"sample_lines": lambda self: [_made_poll(0), '{"block":1, BROKEN}']},
    "broken-first-sample": {"sample_lines": lambda self: ['{"block":0, BROKEN}']},
    "poll-without-row": {"row_lines": lambda self: []},
    "poll-of-another-block": {"sample_lines": lambda self: [_made_poll(1)]},
    "wrong-arm-row": {"row_lines": lambda self: [json.dumps({**_log_row(0, 0.010), "state": "B"})]},
    "wrong-count-row": {"row_lines": lambda self: [json.dumps({**_log_row(0, 0.010), "count": 2})]},
    "broken-row": {"row_lines": lambda self: ["{BROKEN"]},
}


@pytest.mark.parametrize("name", FAULTS_LEFT)
def test_a_driver_that_left_a_sign_of_a_fault_is_not_skipped(tmp_path, monkeypatch, name):
    # sol r13: each of these was HOST_TOO_SLOW, a green run, with the child alive on a moving feed
    for method, stand_in in FAULTS_LEFT[name].items():
        monkeypatch.setattr(_SlowDriver, method, stand_in, raising=False)
    with pytest.raises(AssertionError):
        _live_row_that_may_not_skip(tmp_path, monkeypatch)


def test_a_second_row_on_disk_is_seen_before_its_stdout_line(tmp_path, monkeypatch):
    # sol r13: the driver appends the row before it prints AB_BLOCK
    monkeypatch.setattr(_SlowDriver, "row_lines", lambda self: [json.dumps(_log_row(0, 0.010)), json.dumps(_log_row(1, 5.500))], raising=False)
    monkeypatch.setattr(_SlowDriver, "blocks", lambda self: [_log_row(0, 0.010), _log_row(1, 5.500)])
    _live_row_that_may_not_skip(tmp_path, monkeypatch)


def test_the_live_row_skips_exactly_when_no_later_read_can_have_seen_the_fault_whichever_read_is_late(tmp_path, monkeypatch):
    """One read of one look is late: a look just before the limit, or the deciding one. A child that ends before the cleanup asks is always a
    failure; a second poll is one when it is there as the deciding look reads the samples."""
    seen = set()
    for start in (299_990, 300_000):
        for read in ("feed", "samples", "rows", "status"):
            for to in (300_010, 330_000):
                asked = to if start == 300_000 else to + 50     # the cleanup's status read; after a look before the limit comes one more look
                sampled = 300_000 if start == 300_000 and read in ("rows", "status") else asked
                for at in sorted({299_989, 299_990, 299_991, 299_999, 300_000, 300_001, to - 1, to, to + 1, to + 50, to + 51}):
                    printed = 300_000 if start == 300_000 and read == "status" else asked     # the output is read after the rows, before the status
                    for fault, last in (("ends_ms", asked), ("polls_ms", sampled), ("aborts_ms", printed)):
                        try:
                            _live_row(tmp_path, monkeypatch, stop_at=start, late=(read, to), **{fault: at})
                            got = "passed"
                        except pytest.skip.Exception:
                            got = "skipped"
                        except AssertionError:
                            got = "failed"
                        assert got == ("failed" if at <= last else "skipped"), (start, read, to, fault, at, got)
                        seen.add((fault, got))
    assert len(seen) == 6, seen


def test_a_feed_row_is_as_old_as_the_start_of_its_append_however_long_the_writer_is_held(tmp_path, monkeypatch):
    clock, held = _Clock(), {}
    feed = Feed.__new__(Feed)     # its writer without the thread
    feed.path, feed.temp = tmp_path / "feed.csv", 60.0

    @contextlib.contextmanager
    def held_open(path, mode, encoding):
        clock.ms += held.get("before", 0)
        with Path(path).open(mode, encoding=encoding) as fh:
            yield fh
            clock.ms += held.get("inside", 0)
        clock.ms += held.get("after", 0)

    monkeypatch.setattr(sys.modules[__name__], "time", clock)
    monkeypatch.setattr(sys.modules[__name__], "open", held_open, raising=False)
    # sol r12: the append closes at 285.000 s, the writer goes on at 320.300 s, and the deciding look starts at 320.400 s
    clock.ms, held["after"] = 285_000, 35_300
    feed._row()
    assert clock.ms == 320_300
    with pytest.raises(AssertionError, match="its feed stands still: .* the feed last moved 35.400 s before"):
        _live_row_that_may_not_skip(tmp_path, monkeypatch, feed_stops_ms=round(feed.moved * 1000), look_ms=40_000)
    monkeypatch.setattr(sys.modules[__name__], "time", clock)
    for where in ("before", "inside", "after"):
        for ms in (0, 1, 200, 29_999, 30_000, 35_300):
            held.clear()
            clock.ms, held[where] = 285_000, ms
            feed._row()
            assert feed.moved == 285.0, (where, ms, feed.moved)
    feed.path, clock.ms = tmp_path / "no-such-dir" / "feed.csv", 300_000     # an append that fails moves nothing
    with pytest.raises(OSError):
        feed._row()
    assert feed.moved == 285.0


def test_the_age_of_the_last_poll_is_counted_from_the_read_that_first_saw_it(tmp_path, monkeypatch):
    # sol r10: the samples read first returns a poll at 270.000 s and a later read of the same look returns at 300.000 s
    with pytest.raises(pytest.skip.Exception) as skipped:
        _live_row(tmp_path, monkeypatch, first_poll_ms=270_000, stop_at=270_000, late=("rows", 300_000))
    assert "the last poll first seen 30.050 s before" in str(skipped.value), str(skipped.value)


def test_no_skip_rests_on_a_read_older_than_the_limit_wherever_the_faults_and_the_looks_fall(tmp_path, monkeypatch):
    """Exact oracle over the simulated driver's own event times. A skip comes from a look that started at or after the limit; at that start
    the feed was not still for SLOW_HOST_STILL, at the END of the look there was no exit, second poll or second row, and its ages are exact."""
    limit, budget = SLOW_HOST_LIMIT * 1000, SLOW_HOST_STILL * 1000
    skips = []

    def check(**driver):
        clock = _Clock(driver.pop("stop_at", None))
        fake = _SlowDriver(tmp_path / uuid.uuid4().hex[:8], clock, **driver)
        monkeypatch.setattr(sys.modules[__name__], "time", clock)
        finding, told = _await_second_row(fake, fake)
        start, stops = clock.woke, fake.feed_stops_ms
        still = 0 if stops is None else max(0, start - stops)
        if finding == "feed-still":
            assert still >= budget, (driver, told)
        if finding != "host-too-slow":
            return
        skips.append(driver)
        assert start >= limit, (driver, start, told)
        for event in (fake.ends_ms, fake.polls_ms, fake.second_ms):
            assert event is None or event > clock.ms, (driver, start, clock.ms, told)
        assert still < budget, (driver, start, told)
        age = "no poll seen" if fake.first_seen is None else f"the last poll first seen {max(0, start - fake.first_seen) / 1000:.3f} s before"
        assert told.endswith(f"the feed last moved {still / 1000:.3f} s before, {age}"), (driver, start, told)
        assert f" seen in {start / 1000:.3f} s, " in told, (driver, start, told)

    stops = (None, 0, 269_999, 270_000, 270_050, 285_000, 299_999, 300_001, 330_000)
    ends = (None, 60_000, 299_999, 300_000, 300_001, 300_011, 400_000)
    polls = (None, 5_000, 299_999, 300_001, 400_000)
    for look in (5_000, 40_000, 400_000):     # every fault against every other one, with long looks
        for stop in stops:
            for end in ends:
                for every in polls:
                    check(look_ms=look, feed_stops_ms=stop, ends_ms=end, polls_ms=every)
    # one fault each, with looks that take no time and start 0.05 s apart; then with one late feed read, before the deciding look and in it
    for straddle in ({}, {"stop_at": 299_990, "late": ("feed", 300_010)}, {"stop_at": 300_000, "late": ("feed", 300_010)}):
        for fault in [{"feed_stops_ms": s} for s in stops] + [{"ends_ms": e} for e in ends] + [{"polls_ms": p} for p in polls]:
            check(**fault, **straddle)
    for first in (0, 270_000, 299_950):     # the first poll against the read after it
        for to in (300_000, 300_010, 330_000):
            check(first_poll_ms=first, stop_at=first or 299_950, late=("rows", to))
    assert len(skips) > 50, len(skips)     # the oracle really judged skips


@pytest.mark.parametrize("step", [0.05, 0.3, 0.7, 2.0])
def test_a_wait_sees_what_happened_before_its_deadline(monkeypatch, step):
    for event_ms in range(0, 1_001, 25):
        clock = _Clock()
        monkeypatch.setattr(sys.modules[__name__], "time", clock)
        assert _wait(lambda: clock.ms >= event_ms, 1.0, step), (step, event_ms)
        assert clock.ms < 1_000 + 2 * step * 1000, (step, event_ms, clock.ms)
    clock = _Clock()
    monkeypatch.setattr(sys.modules[__name__], "time", clock)
    assert _wait(lambda: False, 1.0, step) is None and 1_000 <= clock.ms < 1_000 + step * 1000 + 1, (step, clock.ms)


def test_an_attempts_line_that_holds_a_field_twice_is_refused_by_its_name():
    good = _attempt(0, 0.010)
    line = json.dumps(good)
    assert _attempt_lines(line + "\n") == [good]
    for name, value in good.items():
        other = json.dumps({name: value if value is None else 125999999.9 if name.endswith("Ticks") else "x"})[1:-1]
        for text in ("{" + other + ", " + line[1:], line[:-1] + ", " + other + "}"):     # before the real one and after it
            with pytest.raises(AssertionError, match=f"stands twice in one attempts line: {name}"):
                _attempt_lines(text + "\n")


def _assert_slow_host(rows, samples, attempts):
    assert len(rows) >= SLOW_HOST_ROWS, rows
    _assert_applied_log(rows, samples, SLOW_HOST["block_minutes"] * 60, attempts)


def _landed_at(attempts, block):
    """Where in the record the one attempt stands that landed `block` (the revert that ends the window is not a block)."""
    hits = [i for i, a in enumerate(attempts) if a["result"] == "landed" and a["state"] != "REVERTED" and a["block"] == block]
    assert len(hits) == 1, ("one landed attempt per block row", block, attempts)
    return hits[0]


def _landed(attempts, block):
    """The one attempt of the window that landed `block`."""
    return attempts[_landed_at(attempts, block)]


def _whole(record, name):
    """A block number or a slot count of a log record: JSON true equals 1 and 2.0 equals 2 in Python, and the driver writes neither."""
    assert type(record[name]) is int, f"{name}={record[name]!r} is not a whole number: {record}"


def _assert_stamps_in_order(stamps, told):
    """`stamps` are (name, text) in the order the driver takes them: no earlier one may lie more than CLOCK_STEP after a later one."""
    for i, (first, at) in enumerate(stamps):
        for then, later in stamps[i + 1:]:
            assert _in_order(_parse_iso(at), _parse_iso(later)), f"stamps out of order: {then}={later} lies before {first}={at}: {told}"


def _assert_row_stamps(row):
    """A row's own stamps, in the order the driver takes them: the window's start, the start of the block's write, its return
    (`switchWrittenUtc`). The driver writes that last instant into `utc` too, so the two are equal on a host of any speed."""
    _assert_stamps_in_order([(name, row[name]) for name in ("windowStartUtc", "startUtc", "switchWrittenUtc")], row)
    assert _parse_iso(row["utc"]) == _parse_iso(row["switchWrittenUtc"]), f"utc is not when the switch was written: {row}"


def _assert_whole_record(attempts, start):
    """Every attempt of the record, the refused ones and the reverts too, holds what the driver writes, and the readings of all of them come
    from ONE window start."""
    least, most = 0, TICK_MS - 1
    for attempt in attempts:
        _whole(attempt, "block")
        assert attempt["state"] in ("REVERTED", "AB"[attempt["block"] % 2]), f"an attempt of the wrong arm: {attempt}"
        assert attempt["result"] in ("landed", "refused"), f"an attempt with no known result: {attempt}"
        readings = [name for name in ("chose", "due") if attempt[name + "Utc"] is not None]
        _assert_stamps_in_order([(name, attempt[name]) for name in [r + "Utc" for r in readings] + ["startUtc", "endUtc"]], attempt)
        for name in readings:
            low, high = _lost_part(attempt, name, start)
            least, most = max(least, low), min(most, high)
    assert least <= most, f"no one window start renders all the readings of the record: {attempts}"


def _assert_every_landed_block_has_its_row(rows, attempts):
    """The driver writes a block's row right after the attempt that landed it, so the two records name the same blocks. The whole record of
    attempts is judged here too."""
    assert len({r["windowStartUtc"] for r in rows}) == 1, f"the rows are of more than one window: {rows}"
    _assert_whole_record(attempts, _parse_iso(rows[0]["windowStartUtc"]))
    landed = sorted(a["block"] for a in attempts if a["result"] == "landed" and a["state"] != "REVERTED")
    have = [r["block"] for r in rows]
    assert landed == have, f"a landed block and its row do not pair off: landed {landed}, rows {have}"


def _assert_row_is_its_attempt(row, attempt):
    """The row and the attempt that landed it tell of one write: the same start, to the stored precision, and the same arm, which is the one
    the schedule wants for the block, and stamps in the order the driver takes them."""
    _whole(row, "block"), _whole(row, "count"), _whole(attempt, "block")
    # a log that copies the schedule passes every order check if the polls stall long enough, so the starts are compared and not only ordered
    assert row["startUtc"] == attempt["startUtc"], (
        f"startUtc {row['startUtc']} is not the start of the landed attempt, {attempt['startUtc']} "
        f"(a log that copies the schedule, or a stamp taken elsewhere): {row} {attempt}")
    wants = "AB"[row["block"] % 2]
    assert row["state"] == attempt["state"] == wants and row["count"] == 1 + row["block"] % 2, (
        f"block {row['block']}: the row says arm {row['state']} with count {row['count']}, its landed attempt says arm {attempt['state']}, "
        f"the schedule wants arm {wants}: {row} {attempt}")
    # no earlier one of the five may lie more than CLOCK_STEP after a later one
    stamps = [(name, attempt[name]) for name in ("choseUtc", "dueUtc", "startUtc", "endUtc")] + [("switchWrittenUtc", row["switchWrittenUtc"])]
    for i, (first, at) in enumerate(stamps):
        for then, later in stamps[i + 1:]:
            assert _in_order(_parse_iso(at), _parse_iso(later)), f"stamps out of order: {then}={later} lies before {first}={at}: {row} {attempt}"


def _block_at(instant, start, block_s):
    """The block an instant falls in, in whole microseconds (a float quotient is one block off on some edges)."""
    return (instant - start) // timedelta(seconds=block_s)


TICK_MS = 10_000    # 100 ns ticks in a millisecond


def _whole_ticks(attempt, name):
    """The ticks of one reading as the driver writes them: a whole number, or nothing at all (an attempt that chose no block)."""
    ticks = attempt[name + "Ticks"]
    assert ticks is None or type(ticks) is int, f"{name}Ticks={ticks!r} is not a whole number of ticks: {attempt}"
    return ticks


def _lost_part(attempt, name, start):
    """What one reading (`chose` or `due`) says about the part under 1 ms that its cut took off the window start: (least, most), in ticks.

    The ticks are the reading. The text is only the driver's rendering of that same instant: start + the lost part + the ticks, cut to the
    millisecond (`start` is windowStartUtc, itself such a cut). A text no lost part gives is another reading than the ticks."""
    text, ticks = attempt[name + "Utc"], _whole_ticks(attempt, name)
    told = (_parse_iso(text) - start) // timedelta(milliseconds=1) * TICK_MS
    least, most = max(0, told - ticks), min(TICK_MS - 1, told - ticks + TICK_MS - 1)
    assert least <= most, f"{name}Utc={text} and {name}Ticks={ticks} are not one reading: {attempt}"
    return least, most


def _reading(attempt, name, start):
    """One reading of an attempt, in exact ticks since the window start, after its text was found to render it."""
    _lost_part(attempt, name, start)
    return attempt[name + "Ticks"]


def _readings(attempt, start):
    """(the CHOOSING reading, the DUE reading) of an attempt in ticks. The window has ONE start, so the two texts must allow one lost part."""
    chose, due = _lost_part(attempt, "chose", start), _lost_part(attempt, "due", start)
    assert max(chose[0], due[0]) <= min(chose[1], due[1]), (
        f"no one window start renders choseUtc={attempt['choseUtc']} with choseTicks={attempt['choseTicks']} "
        f"and dueUtc={attempt['dueUtc']} with dueTicks={attempt['dueTicks']}: {attempt}")
    return attempt["choseTicks"], attempt["dueTicks"]


def _blocks_read(row, attempt, block_s):
    """(the block of the attempt's CHOOSING reading, the block of its DUE reading), judged in whole ticks, so a reading on an edge is exact."""
    start, width = _parse_iso(row["windowStartUtc"]), round(block_s * 1000) * TICK_MS
    chose, due = _readings(attempt, start)
    return chose // width, due // width


def _assert_block_of_its_readings(row, attempt, block_s):
    """The row holds the block of the reading it was CHOSEN on, and it was not stale at the attempt's own DUE reading. Equal blocks are not
    asked of the due reading: a clock stepped back across an edge between the two leaves the driver, rightly, on the later block. That step
    is bounded by CLOCK_STEP; forwards the two may lie any time apart (a pause is the host's right)."""
    chose, due = _blocks_read(row, attempt, block_s)
    chose_ticks, due_ticks = _readings(attempt, _parse_iso(row["windowStartUtc"]))
    back = chose_ticks - due_ticks
    assert due <= row["block"], f"block {row['block']} landed when block {due} was due: {row} {attempt}"
    assert row["block"] == chose, f"block {row['block']} was chosen on a reading in block {chose}: {row} {attempt}"
    assert back <= CLOCK_STEP // timedelta(milliseconds=1) * TICK_MS, f"the due reading lies too far before the choosing one: {row} {attempt}"


def _assert_blocks_fit_their_stamps(rows, block_s, attempts):
    """Every row holds the block its landed attempt read (_assert_block_of_its_readings) and that attempt's start and arm
    (_assert_row_is_its_attempt), and no row is ahead of its own stamp."""
    for r in rows:
        landed = _landed(attempts, r["block"])
        _assert_block_of_its_readings(r, landed, block_s)
        chose, _due = _blocks_read(r, landed, block_s)
        assert r["block"] == chose, f"block {r['block']} was applied when block {chose} was chosen: {r}"
        stamped = _block_at(_parse_iso(r["startUtc"]) + CLOCK_STEP, _parse_iso(r["windowStartUtc"]), block_s)
        assert r["block"] <= stamped, f"block {r['block']} is ahead of its own stamp: {r}"
        _assert_row_is_its_attempt(r, landed)
    assert [r["block"] for r in rows] == sorted({r["block"] for r in rows}), rows
    _assert_every_landed_block_has_its_row(rows, attempts)


def _assert_applied_log(rows, samples, block_s, attempts):
    _assert_blocks_fit_their_stamps(rows, block_s, attempts)
    applied = {r["block"] for r in rows}
    for sample in samples:     # every poll of the window, not only the last one before each row
        _whole(sample, "block")
        assert sample["block"] in applied and sample["state"] == "AB"[sample["block"] % 2], f"a poll of no applied block or arm: {sample}"
        assert _is_stamp(sample["utc"]), f"a poll without a stamp: {sample}"
    start = _parse_iso(rows[0]["windowStartUtc"])
    for r in rows:
        assert _in_order(_parse_iso(r["startUtc"]), _parse_iso(r["switchWrittenUtc"])), f"startUtc was stamped after the switch was written: {r}"
        # the driver writes one instant into both fields, so they are equal on a host of any speed
        assert _parse_iso(r["utc"]) == _parse_iso(r["switchWrittenUtc"]), f"utc is not when the switch was written: {r}"
    for prev, r in zip(rows, rows[1:]):
        polled = [_parse_iso(s["utc"]) for s in samples if s["block"] == prev["block"]]
        assert polled, ("no poll saw the block before this one", prev, samples)
        # the next state cannot have been applied before the last poll of the one before it, and it is the block due after that poll
        assert _in_order(max(polled), _parse_iso(r["startUtc"])), f"startUtc predates a poll that still ran under block {prev['block']}: {r}"
        assert r["block"] >= _block_at(max(polled) - CLOCK_STEP, start, block_s), r


def test_r2_A2_the_evaluator_attributes_by_when_a_block_was_applied_not_by_the_schedule(tmp_path):
    win, hs = build_window(tmp_path, "latehost")
    rows = [json.loads(line) for line in (win / "ab-blocks.jsonl").read_text(encoding="utf-8").splitlines()]
    rows[1]["startUtc"] = iso(block_start(1) + timedelta(minutes=10))     # block 1 (B) was applied 10 minutes late
    (win / "ab-blocks.jsonl").write_text("\n".join(json.dumps(r) for r in rows) + "\n", encoding="ascii")
    enq = block_start(1) + timedelta(minutes=5)
    _add_ticket(hs, "lateB", "mlv:LATE:build", enq, enq + timedelta(seconds=20), enq + timedelta(seconds=80))
    v, _ = evaluate(tmp_path, "latehost", win, hs)
    holds = {json.loads(line)["ticket"]: json.loads(line) for line in (win / "ab-holds.jsonl").read_text(encoding="utf-8").splitlines()}
    assert holds["lateB"]["arm"] == "A", "at +5 min block 1 had not been applied yet: the state in force was A"
    assert holds["lateB"]["block"] == 0
    # every B ticket enqueued in block 1's first 4.5 min now belongs to the A that was really in force (5 builds), plus lateB itself
    assert v["arms"]["A"]["build"]["n_closed"] == 21 and v["arms"]["B"]["build"]["n_closed"] == 10


def test_r2_A3_an_unguarded_event_after_the_last_poll_still_ends_the_window_aborted(tmp_path, me):
    w = World(tmp_path, "lateevent", me)
    try:
        proc = w.start(0.004, 0.2, poll=5)     # polls at ~0, 5, 10 s; the window ends at 14.4 s
        assert _wait(lambda: w.blocks(), 60)
        end = datetime.strptime(w.blocks()[0]["windowEndUtc"], "%Y-%m-%dT%H:%M:%S.%fZ").replace(tzinfo=UTC)
        assert _wait(lambda: datetime.now(UTC) >= end - timedelta(seconds=1.6), 60)
        w.append_ledger({"at": iso(datetime.now(UTC)), "event": "unguarded", "ticket": "late-u", "label": "mlv:X:build", "reason": "t"})
        assert proc.wait(timeout=60) == 3, w.text()
        assert w.receipt()["state"] == "ABORTED" and w.receipt()["reason"].startswith("unguarded"), w.receipt()
        assert w.switch_doc()["state"] == "REVERTED"
    finally:
        w.close()


def test_r2_A4_a_refusal_whose_revert_cannot_be_proven_exits_4_not_2(tmp_path, me):
    w = World(tmp_path, "refuserevert", me)
    holder = None
    try:
        w.switch.write_text(json.dumps(switch_doc(me)), encoding="ascii")    # a live count-2 switch left by something else
        holder = open(w.switch, "rb")                                        # and a reader that will not let go
        out = subprocess.run(w.args(0.05, 0.05, ["-SwitchRetrySeconds", "1"]), capture_output=True, text=True, timeout=120)
        holder.close()
        holder = None
        assert out.returncode == 4, (out.returncode, out.stdout, out.stderr)
        assert "AB_REVERT_FAILED" in out.stdout and "AB_REFUSED" in out.stdout
        assert not w.window.exists()
    finally:
        if holder:
            holder.close()
        w.close()


def _lock_exclusively(path: Path):
    import ctypes
    from ctypes import wintypes
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateFileW.restype = wintypes.HANDLE
    k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    handle = k32.CreateFileW(str(path), 0x80000000, 0, None, 3, 0x80, None)    # GENERIC_READ, share mode 0 (nothing), OPEN_EXISTING
    assert handle not in (None, wintypes.HANDLE(-1).value), "could not lock the file for the test"
    return lambda: k32.CloseHandle(handle)


@pytest.mark.parametrize("which", ["fast-suites", "heavy-slot-cli"])
def test_r2_A5_a_preflight_read_that_fails_is_a_refusal_not_an_abort(tmp_path, me, which):
    w = World(tmp_path, "locked-" + which, me)
    release = None
    try:
        target = w.fast if which == "fast-suites" else w.hs / "bin" / "heavy-slot.ps1"
        release = _lock_exclusively(target)
        out = subprocess.run(w.args(0.05, 0.05), capture_output=True, text=True, timeout=120)
        release()
        release = None
        assert out.returncode == 2 and "AB_REFUSED reason=preflight-failed" in out.stdout, (out.returncode, out.stdout, out.stderr)
        assert not w.window.exists() and not w.switch.exists()
    finally:
        if release:
            release()
        w.close()


def test_r2_A6_unparseable_block_rows_are_no_input_and_unparseable_samples_are_skipped(tmp_path):
    for name, row in (("blockx", {"block": "x", "state": "A", "startUtc": iso(T0), "endUtc": iso(block_start(1)), "windowStartUtc": iso(T0), "windowEndUtc": iso(block_start(6))}),
                      ("statec", {"block": 0, "state": "C", "startUtc": iso(T0), "endUtc": iso(block_start(1)), "windowStartUtc": iso(T0), "windowEndUtc": iso(block_start(6))})):
        win, hs = build_window(tmp_path, name)
        (win / "ab-blocks.jsonl").write_text(json.dumps(row) + "\n", encoding="ascii")
        out = _ps(["-File", str(EVALUATOR), "-WindowDir", str(win), "-HeavySlotDir", str(hs), "-SkipHeadroom", "-EventProbeFile", str(tmp_path / name / "event.txt")])
        assert out.returncode == 2 and "AB_EVAL_NO_INPUT" in out.stdout, (name, out.returncode, out.stdout, out.stderr)
    win, hs = build_window(tmp_path, "badsample")
    _append_sample(win, {"utc": iso(block_start(1) + timedelta(minutes=1, seconds=30)), "block": 1, "state": "B", "holders": "x", "temp_c": "hot", "cpu_pct": 60.0, "freq_mhz": 4400.0, "free_commit_gb": 60.0})
    _append_sample(win, {"utc": "not-a-date", "holders": 2})
    v, _ = evaluate(tmp_path, "badsample", win, hs)
    # r6 (b) supersedes the r2 "typed skip": an unparseable sample is UNKNOWN evidence and fails the measurement closed
    assert v["verdict"] == "INCONCLUSIVE" and "unknown evidence" in v["reason"], v
    assert v["input_problems"]["unknown_evidence"] == 2, v["input_problems"]


def test_r2_A7_the_driver_never_writes_over_what_it_only_reads(tmp_path, me):
    w = World(tmp_path, "overlap", me)
    try:
        cli = w.hs / "bin" / "heavy-slot.ps1"
        before = cli.read_bytes()
        args = w.args(0.05, 0.05)
        args[args.index("-SwitchPath") + 1] = str(cli)
        out = subprocess.run(args, capture_output=True, text=True, timeout=120)
        assert out.returncode == 2 and "AB_REFUSED reason=path-overlap" in out.stdout, (out.returncode, out.stdout, out.stderr)
        assert cli.read_bytes() == before, "heavy-slot.ps1 was overwritten"
        args = w.args(0.05, 0.05)
        args[args.index("-WindowDir") + 1] = str(w.hs / "window")
        out = subprocess.run(args, capture_output=True, text=True, timeout=120)
        assert out.returncode == 2 and "AB_REFUSED reason=path-overlap" in out.stdout and not (w.hs / "window").exists(), (out.stdout, out.stderr)
    finally:
        w.close()


def test_r2_A7_the_attempts_file_is_never_a_read_input_the_switch_or_the_window_evidence(tmp_path, me):
    # -SwitchAttemptsFile is APPENDED to, so it is one more path the driver writes: it may not be anything it reads, the switch (or its
    # lock / temp name), or lie in the window dir.
    w = World(tmp_path, "attemptsoverlap", me)
    try:
        ledger = w.hs / "ledger.jsonl"
        for target in (ledger, w.switch, Path(str(w.switch) + ".lock"), Path(str(w.switch) + ".tmp"), w.window / "ab-blocks.jsonl"):
            out = subprocess.run(w.args(0.003, 0.05, ["-SwitchAttemptsFile", str(target)]), capture_output=True, text=True, timeout=120)
            assert out.returncode == 2 and "AB_REFUSED reason=path-overlap" in out.stdout, (target, out.returncode, out.stdout, out.stderr)
            assert ledger.read_bytes() == b"" and not w.switch.exists() and not w.window.exists(), (target, "a refused run wrote something")
    finally:
        w.close()


def test_r2_A7_the_evaluator_refuses_a_window_dir_under_the_heavy_slot_dir(tmp_path):
    win, hs = build_window(tmp_path, "evaloverlap")
    for item in win.iterdir():
        shutil.copy(item, hs / item.name)
    out = _ps(["-File", str(EVALUATOR), "-WindowDir", str(hs), "-HeavySlotDir", str(hs), "-SkipHeadroom"])
    assert out.returncode == 2 and "AB_EVAL_REFUSED" in out.stdout, (out.returncode, out.stdout, out.stderr)
    assert not (hs / "ab-verdict.json").exists() and not (hs / "ab-holds.jsonl").exists()


def test_r2_A9_the_holders_minutes_never_run_past_the_window_end(tmp_path):
    win, hs = build_window(tmp_path, "lastsample")
    receipt = json.loads((win / "ab-receipt.json").read_text(encoding="utf-8"))
    receipt["pollSeconds"] = 7200.0
    (win / "ab-receipt.json").write_text(json.dumps(receipt), encoding="ascii")
    row = {"utc": iso(block_start(N_BLOCKS) - timedelta(seconds=60)), "block": 5, "state": "B", "holders": 2, "temp_c": 80.0, "cpu_pct": 60.0, "freq_mhz": 4400.0, "free_commit_gb": 60.0}
    (win / "ab-samples.jsonl").write_text(json.dumps(row) + "\n", encoding="ascii")
    v, _ = evaluate(tmp_path, "lastsample", win, hs)
    minutes = v["samples_by_live_holders"]["holders_2_plus"]["minutes"]
    assert 0.9 <= minutes <= 1.01, f"one sample 60 s before the window end stands for 60 s, not {minutes} min"


def test_r2_A10_a_second_driver_with_another_mutex_name_but_the_same_switch_is_refused(tmp_path, me):
    w = World(tmp_path, "sameswitch", me)
    try:
        first = w.start(0.2, 0.2)
        assert _wait(lambda: (w.switch_doc() or {}).get("driverPid") == first.pid, 60), w.text()
        args = w.args(0.2, 0.2)
        args[args.index("-WindowDir") + 1] = str(w.root / "window-b")
        args[args.index("-MutexName") + 1] = "Global\\MLV-HeavySlotAbDriver-other-" + uuid.uuid4().hex[:8]
        second = subprocess.run(args, capture_output=True, text=True, timeout=120)
        assert second.returncode == 2 and "AB_REFUSED reason=driver-running" in second.stdout, (second.returncode, second.stdout, second.stderr)
        assert not (w.root / "window-b").exists()
        assert (w.switch_doc() or {}).get("driverPid") == first.pid and (w.switch_doc() or {}).get("state") in ("A", "B")
        (w.window / "ab-stop").write_text("stop", encoding="ascii")
        assert first.wait(timeout=60) == 3
    finally:
        w.close()


# ---------------------------------------------------------------------------------------------------------------------------
# round r4 (head bd40d96d): the CI red, adversary pass 2 (ten majors) and the Dot advisory, each fed its own input
# ---------------------------------------------------------------------------------------------------------------------------
def _parse_iso(s: str) -> datetime:
    assert re.fullmatch(r"[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{3}Z", s), f"not a stamp of the driver (Get-IsoUtc): {s!r}"
    return datetime.strptime(s, "%Y-%m-%dT%H:%M:%S.%fZ").replace(tzinfo=UTC)


def test_r4_ci_a_reader_that_holds_the_switch_for_seconds_does_not_end_the_window(tmp_path, me):
    """CI run 44251460414: the atomic rewrite gave up after ~1 s of 'access denied' and the window ended as driver-exception. A reader
    that keeps the file open past that budget (a slow runner) must be waited out, not abort a 24 h window."""
    w = World(tmp_path, "holdreader", me)
    holder = None
    try:
        proc = w.start(0.01, 0.07)     # 36 s window, 4.2 s blocks
        assert _wait(lambda: (w.switch_doc() or {}).get("state") == "A", 60), w.text()
        holder = open(w.switch, "rb")  # not delete-shared: the rewrite at the 4.2 s edge cannot replace the file while this is open
        time.sleep(7.0)                # past the old 1 s budget by several seconds, well inside the new one
        holder.close()
        holder = None
        code = proc.wait(timeout=120)
        assert code == 0, w.text()
        assert w.receipt()["state"] == "DONE" and w.receipt()["switchFinal"] == "REVERTED"
    finally:
        if holder:
            holder.close()
        w.close()


def _junction(link: Path, target: Path):
    out = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(target)], capture_output=True, text=True)
    assert out.returncode == 0, out.stdout + out.stderr


def test_r4_A1_a_switch_reached_through_a_junction_into_the_heavy_slot_dir_is_refused(tmp_path, me):
    w = World(tmp_path, "junction-driver", me)
    link = w.root / "alias"
    try:
        _junction(link, w.hs)
        args = w.args(0.05, 0.05)
        args[args.index("-SwitchPath") + 1] = str(link / "switch.json")
        out = subprocess.run(args, capture_output=True, text=True, timeout=120)
        assert out.returncode == 2 and "AB_REFUSED reason=path-overlap" in out.stdout, (out.returncode, out.stdout, out.stderr)
        assert not (w.hs / "switch.json").exists() and not (w.hs / "switch.json.lock").exists(), "the driver wrote into the HeavySlot dir through the alias"
    finally:
        if link.exists():
            os.rmdir(link)
        w.close()


def test_r4_A1_an_evaluator_window_dir_reached_through_a_junction_into_the_heavy_slot_dir_is_refused(tmp_path):
    win, hs = build_window(tmp_path, "junction-eval")
    link = tmp_path / "junction-eval" / "alias"
    _junction(link, hs)
    try:
        out = _ps(["-File", str(EVALUATOR), "-WindowDir", str(link / "window"), "-HeavySlotDir", str(hs), "-SkipHeadroom"])
        assert out.returncode == 2 and "AB_EVAL_REFUSED" in out.stdout, (out.returncode, out.stdout, out.stderr)
        assert not (hs / "window").exists()
    finally:
        os.rmdir(link)


def test_r4_A2_two_drivers_that_pass_the_unused_check_together_cannot_share_a_window_dir(tmp_path, me):
    w = World(tmp_path, "claimrace", me)
    try:
        procs = []
        for tag in "12":
            a = w.args(0.004, 0.05, ["-WindowClaimDelaySeconds", "3"])
            a[a.index("-SwitchPath") + 1] = str(w.root / f"switch-{tag}.json")
            a[a.index("-MutexName") + 1] = "Global\\MLV-HeavySlotAbDriver-test-" + uuid.uuid4().hex[:12]
            procs.append(subprocess.Popen(a, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True))
        outs = [p.communicate(timeout=120) for p in procs]
        codes = sorted(p.returncode for p in procs)
        text = "\n".join(o + e for o, e in outs)
        assert codes.count(2) == 1 and "AB_REFUSED reason=window-dir-used" in text, (codes, text)
        assert (w.window / "ab-window.lock").exists()
        rows = w.blocks()
        assert len({r["windowStartUtc"] for r in rows}) == 1, "two windows were written into one directory"
    finally:
        w.close()


def test_r4_A3_a_ledger_that_cannot_be_read_ends_the_window_aborted_not_clean(tmp_path, me):
    w = World(tmp_path, "ledgerlock", me)
    release = None
    try:
        release = _lock_exclusively(w.hs / "ledger.jsonl")
        proc = w.start(0.004, 0.05)
        code = proc.wait(timeout=90)
        release()
        release = None
        assert code == 3, (code, w.text())
        assert w.receipt()["state"] == "ABORTED" and w.receipt()["reason"].startswith("ledger-unreadable"), w.receipt()
        assert w.switch_doc()["state"] == "REVERTED"
    finally:
        if release:
            release()
        w.close()


def test_r4_A3_a_held_record_that_cannot_be_parsed_ends_the_window_aborted(tmp_path, me):
    w = World(tmp_path, "heldbad", me)
    try:
        (w.hs / "held" / "broken.json").write_text('{"ticket": "broken", "pid": ', encoding="ascii")
        code = w.start(0.004, 0.05).wait(timeout=90)
        assert code == 3, (code, w.text())
        assert w.receipt()["reason"].startswith("held-unreadable"), w.receipt()
    finally:
        w.close()


def test_r4_A3_a_receipt_that_stays_unreadable_ends_the_window_aborted(tmp_path, me):
    w = World(tmp_path, "receiptbad", me)
    try:
        proc = w.start(0.004, 0.05, ["-ReceiptGiveUpReads", "3"])
        assert _wait(lambda: w.blocks(), 60), w.text()
        (w.hs / "receipts" / (datetime.now(UTC).strftime("%Y%m%dT%H%M%S") + "777Z-3-badbad.json")).write_text('{"ticket": "x', encoding="ascii")
        code = proc.wait(timeout=90)
        assert code == 3, (code, w.text())
        assert w.receipt()["reason"].startswith("receipt-unreadable"), w.receipt()
    finally:
        w.close()


def test_r4_A9_a_final_receipt_that_cannot_be_written_never_reads_as_done(tmp_path, me):
    w = World(tmp_path, "rcptfail", me)
    try:
        proc = w.start(0.004, 0.05)
        assert _wait(lambda: w.blocks(), 60), w.text()
        (w.window / "ab-receipt.json").mkdir()      # something else took the receipt's name after preflight
        code = proc.wait(timeout=90)
        text = w.text()
        assert code == 5 and "AB_RECEIPT_FAILED" in text and "AB_DONE" not in text, (code, text)
        assert w.switch_doc()["state"] == "REVERTED" and _reader_counts(tmp_path, w.switch) == 1
    finally:
        w.close()


def test_r4_A10_the_blocks_log_takes_the_start_before_the_switch_is_written(tmp_path, me):
    w = World(tmp_path, "prestart", me)
    try:
        proc = w.start(0.004, 0.05, ["-PostSwitchDelaySeconds", "2"])    # the driver is descheduled for 2 s right after each write
        seen = {}

        def b_written():
            doc = w.switch_doc()
            if doc and doc.get("state") == "B" and "updatedUtc" in doc:
                seen["updated"], seen["block"] = _parse_iso(doc["updatedUtc"]), doc["block"]
                return True
            return False

        assert _wait(b_written, 60), w.text()
        assert _wait(lambda: any(r["block"] == seen["block"] for r in w.blocks()), 60), w.text()
        row = next(r for r in w.blocks() if r["block"] == seen["block"])
        # updatedUtc is stamped inside the write attempt, after startUtc: an order (a stamp taken after the 2 s pause below is red)
        assert _in_order(_parse_iso(row["startUtc"]), seen["updated"]), f"startUtc {row['startUtc']} is later than the write {seen['updated']}"
        assert "switchWrittenUtc" in row and _in_order(_parse_iso(row["startUtc"]), _parse_iso(row["switchWrittenUtc"]))
        proc.wait(timeout=90)
    finally:
        w.close()


def test_r4_A8_a_c_drive_a_mebibyte_under_the_floor_is_refused_not_rounded_up(tmp_path, me):
    w = World(tmp_path, "diskround", me)
    try:
        out = subprocess.run(w.args(0.05, 0.05, ["-DiskProbeBytes", "42948624384"]), capture_output=True, text=True, timeout=120)    # 40 GiB minus 1 MiB
        assert out.returncode == 2 and "AB_REFUSED reason=low-disk" in out.stdout, (out.returncode, out.stdout, out.stderr)
    finally:
        w.close()


def test_r4_A8_holders2_time_a_fraction_under_the_floor_is_inconclusive_not_rounded_up(tmp_path):
    win, hs = build_window(tmp_path, "minround")
    receipt = json.loads((win / "ab-receipt.json").read_text(encoding="utf-8"))
    receipt["pollSeconds"] = 59.9
    (win / "ab-receipt.json").write_text(json.dumps(receipt), encoding="ascii")
    rows = []
    for m in range(5):
        rows.append({"utc": iso(block_start(0) + timedelta(minutes=m)), "block": 0, "state": "A", "holders": 1, "temp_c": 72.0, "cpu_pct": 60.0, "freq_mhz": 4500.0, "free_commit_gb": 65.0})
    for m in range(30):
        rows.append({"utc": iso(block_start(1) + timedelta(minutes=m)), "block": 1, "state": "B", "holders": 2, "temp_c": 70.0, "cpu_pct": 60.0, "freq_mhz": 4400.0, "free_commit_gb": 60.0})
    (win / "ab-samples.jsonl").write_text("\n".join(json.dumps(r) for r in rows) + "\n", encoding="ascii")
    v, _ = evaluate(tmp_path, "minround", win, hs)
    # 29 samples stand 60 s each and the last one 59.9 s: 1799.9 s = 29.998 min, under the 30 min floor (it prints as 30.0)
    assert v["verdict"] == "INCONCLUSIVE" and "holders>=2 time" in v["reason"], v


def test_r4_A4_a_reaped_held_row_without_an_admit_row_still_excludes_its_receipt(tmp_path):
    win, hs = build_window(tmp_path, "reapnoadmit")
    enq = block_start(1) + timedelta(minutes=1)
    rec = {"ticket": "r1", "label": "mlv:REAP:build", "class": "shared", "wholeMachine": False, "slotCount": 1, "slots": [0], "enqueuedAt": iso7(enq),
           "admittedAt": iso7(enq + timedelta(minutes=1)), "finishedAt": iso7(enq + timedelta(minutes=2)), "waitedMs": 60000, "exit": {"source": "child", "code": 0}}
    (hs / "receipts" / "r1.json").write_text(json.dumps(rec), encoding="ascii")
    with open(hs / "ledger.jsonl", "a", encoding="ascii") as fh:
        fh.write(json.dumps({"at": iso7(enq + timedelta(minutes=1, seconds=30)), "event": "reaped", "kind": "held", "ticket": "r1", "pid": 1}) + "\n")
    v, _ = evaluate(tmp_path, "reapnoadmit", win, hs)
    assert "r1" in v["dead_holders"]["tickets"], v["dead_holders"]
    assert v["arms"]["B"]["build"]["n_closed"] == 15, "a reaped holder's receipt must not enter the statistics"


def test_r4_A5_a_never_admitted_wait_that_ends_in_another_block_is_spill_not_a_timed_out_wait(tmp_path):
    win, hs = build_window(tmp_path, "waitcross")
    enq = block_start(1) - timedelta(seconds=10)
    rec = {"ticket": "to1", "label": "mlv:SLOW:build", "class": "shared", "wholeMachine": False, "slotCount": 1, "enqueuedAt": iso7(enq), "waitedMs": 20000}
    (hs / "receipts" / "to1.json").write_text(json.dumps(rec), encoding="ascii")
    with open(hs / "ledger.jsonl", "a", encoding="ascii") as fh:
        fh.write(json.dumps({"at": iso7(block_start(1) + timedelta(seconds=10)), "event": "tool-exit", "ticket": "to1", "label": "mlv:SLOW:build", "code": 75, "reason": "timed out waiting for the slot"}) + "\n")
    v, _ = evaluate(tmp_path, "waitcross", win, hs)
    assert v["arms"]["A"]["timed_out_waiting"] == 0 and v["arms"]["B"]["timed_out_waiting"] == 0
    assert v["spill"]["count"] == 1 and v["spill"]["tickets"][0]["ticket"] == "to1"


def test_r4_A6_a_b_sample_with_no_free_commit_reading_is_not_dropped_from_the_minimum(tmp_path):
    win, hs = build_window(tmp_path, "nullcommit")
    rows = [json.loads(line) for line in (win / "ab-samples.jsonl").read_text(encoding="utf-8").splitlines()]
    next(r for r in rows if r["state"] == "B")["free_commit_gb"] = None
    (win / "ab-samples.jsonl").write_text("\n".join(json.dumps(r) for r in rows) + "\n", encoding="ascii")
    v, _ = evaluate(tmp_path, "nullcommit", win, hs)
    assert v["verdict"] == "INCONCLUSIVE" and "free commit" in v["reason"], v


def test_r4_A7_a_receipt_written_during_the_window_that_cannot_be_read_is_inconclusive(tmp_path):
    win, hs = build_window(tmp_path, "rcptlocked", a_build=[100] * 15, a_pytest=[100] * 12, b_build=[50] * 12 + [800] * 3, b_pytest=[20] * 12)
    bad = hs / "receipts" / "t001.json"
    release = _lock_exclusively(bad)
    try:
        v, _ = evaluate(tmp_path, "rcptlocked", win, hs)
    finally:
        release()
    assert v["verdict"] == "INCONCLUSIVE" and "receipt" in v["reason"].lower() and "cannot be read" in v["reason"], v
    assert v["input_problems"]["receipts_unreadable"] == 1


def test_r4_A7_an_old_unreadable_receipt_and_unparseable_ledger_lines_are_counted_not_fatal(tmp_path):
    win, hs = build_window(tmp_path, "oldbad")
    old = hs / "receipts" / "ancient.json"
    old.write_text("{not json", encoding="ascii")
    ancient = datetime(2020, 1, 1, tzinfo=UTC).timestamp()
    os.utime(old, (ancient, ancient))
    with open(hs / "ledger.jsonl", "a", encoding="ascii") as fh:
        fh.write("this is not json\n")
    v, _ = evaluate(tmp_path, "oldbad", win, hs)
    # r6 (b): the old receipt is still placed out of the window by its write time, but a ledger line that does not parse cannot be placed
    # at all: it is unknown evidence, so the verdict is INCONCLUSIVE (it used to be counted and ignored)
    assert v["verdict"] == "INCONCLUSIVE" and "unknown evidence" in v["reason"] and "ledger.jsonl=1" in v["reason"], v
    assert v["input_problems"]["receipts_unreadable"] == 0 and v["input_problems"]["ledger_lines_unparseable"] == 1, v["input_problems"]


def test_r4_A11_a_holders_value_that_overflows_is_a_typed_skip_not_an_eval_error(tmp_path):
    win, hs = build_window(tmp_path, "overflow")
    _append_sample(win, {"utc": iso(block_start(1) + timedelta(minutes=1, seconds=30)), "block": 1, "state": "B", "holders": 1e20, "temp_c": 80.0, "cpu_pct": 60.0, "freq_mhz": 4400.0, "free_commit_gb": 60.0})
    _append_sample(win, {"utc": iso(block_start(1) + timedelta(minutes=1, seconds=40)), "block": 1, "state": "B", "holders": 2.5, "temp_c": 80.0, "cpu_pct": 60.0, "freq_mhz": 4400.0, "free_commit_gb": 60.0})
    v, out = evaluate(tmp_path, "overflow", win, hs)
    # r6 (b): still no eval error, but an out-of-range or fractional holders value is unknown evidence, never a skip
    assert "AB_EVAL_ERROR" not in out and v["verdict"] == "INCONCLUSIVE" and "unknown evidence" in v["reason"], (out, v)
    assert v["input_problems"]["samples_skipped"] == 2 and v["input_problems"]["unknown_evidence"] == 2, v["input_problems"]


def test_r4_I1_adoption_needs_enough_b_pytest_tickets_that_really_ran_at_slotcount_2(tmp_path):
    win, hs = build_window(tmp_path, "noslot2", b_slot_count=1)
    v, _ = evaluate(tmp_path, "noslot2", win, hs)
    assert v["b_pytest"] == {"tickets": 12, "ran_at_slotcount_2": 0}
    assert v["verdict"] == "INCONCLUSIVE" and "slotCount 2" in v["reason"], v
    assert v["thresholds"]["min_b_pytest_at_slotcount_2"] == 10


def _write_feed_rows(path: Path, rows):
    path.write_text(FEED_HEADER, encoding="ascii")
    with open(path, "a", encoding="ascii") as fh:
        for when in rows:
            fh.write(when.strftime("%d.%m.%Y,%H:%M:%S.") + f"{when.microsecond // 1000:03d}" + ",20.0,60.0,40.0,No,No\n")


def test_r4_B1_a_feed_whose_only_rows_are_in_the_future_is_refused_at_preflight(tmp_path, me):
    w = World(tmp_path, "futurefeed", me)
    try:
        w.feed.close()
        _write_feed_rows(w.feed_path, [datetime.now() + timedelta(hours=1)])
        out = subprocess.run(w.args(0.004, 0.05), capture_output=True, text=True, timeout=120)
        assert out.returncode == 2 and "AB_REFUSED reason=feed-future" in out.stdout, (out.returncode, out.stdout, out.stderr)
        assert not w.window.exists()
    finally:
        w.close()


def test_r4_B1_a_frozen_future_row_cannot_hide_a_stalled_feed(tmp_path, me):
    w = World(tmp_path, "frozenfuture", me)
    try:
        proc = w.start(0.004, 0.2, ["-FeedAbortSeconds", "1.5"])
        assert _wait(lambda: len(w.samples()) >= 3, 60), w.text()
        w.feed.paused = True
        time.sleep(0.6)
        with open(w.feed_path, "a", encoding="ascii") as fh:
            fut = datetime.now() + timedelta(hours=1)
            fh.write(fut.strftime("%d.%m.%Y,%H:%M:%S.") + f"{fut.microsecond // 1000:03d}" + ",20.0,60.0,40.0,No,No\n")
        code = proc.wait(timeout=90)
        assert code == 3 and w.receipt()["reason"].startswith("stale-feed"), (code, w.text())
    finally:
        w.close()


# ---------------------------------------------------------------------------------------------------------------------------
# round r5 (head 5c232129): adversary pass 4 (A1-A7 introduced majors), each fed its own input. Every test fails on 5c232129.
# ---------------------------------------------------------------------------------------------------------------------------
def _switch_attempts(path: Path, driver_pid: int) -> list:
    """Every switch rewrite attempt of a finished driver, in order (its -SwitchAttemptsFile). Read strictly: each line is one attempt, and
    `driver_pid` (from the run's own receipt) wrote it: a file made by another run after the preflight is not this run's evidence."""
    attempts = _attempt_lines(path.read_bytes().decode("ascii"))
    others = [a.get("driverPid") for a in attempts if type(a.get("driverPid")) is not int or a["driverPid"] != driver_pid]
    assert not others, f"the attempts file is of another run than driver {driver_pid}: its lines name {others}"
    return attempts


def _one_of_each(pairs):
    """A JSON object's fields; a name that stands twice is refused (json.loads would keep the last one without a word)."""
    names = [name for name, _ in pairs]
    twice = sorted({name for name in names if names.count(name) > 1})
    assert not twice, f"a field stands twice in one attempts line: {', '.join(twice)}"
    return dict(pairs)


def _attempt_lines(text: str) -> list:
    assert re.fullmatch(r"(\{[ -~]*\}\n)+", text), ("not the attempts writer's lines", text)
    attempts = [json.loads(line, object_pairs_hook=_one_of_each) for line in text[:-1].split("\n")]
    for attempt in attempts:
        _whole_ticks(attempt, "chose"), _whole_ticks(attempt, "due")
    return attempts


def _refusals(attempts: list) -> list:
    return [_parse_iso(a["endUtc"]) for a in attempts if a["result"] == "refused"]


def _assert_row_is_the_landed_attempt(row, attempts, released):
    """A row holds the start and the arm of the attempt that LANDED, and not a start from before the holder let go."""
    _assert_row_is_its_attempt(row, _landed(attempts, row["block"]))
    assert _parse_iso(row["startUtc"]) >= released - timedelta(milliseconds=150), (
        f"startUtc {row['startUtc']} predates the release {released}: tickets run under A would be attributed to B")


def _assert_landed_after_refusals(row, attempts):
    """A row's startUtc belongs to the attempt that LANDED: no earlier than the last refusal that stands BEFORE that attempt in the record (a
    refusal after it belongs to a later block, whatever its stamps say). Returns that refusal."""
    before = _refusals(attempts[:_landed_at(attempts, row["block"])])
    assert before, ("no refusal before this row's attempt", row, attempts)
    assert _in_order(before[-1], _parse_iso(row["startUtc"])), f"startUtc {row['startUtc']} predates an attempt refused at {before[-1]}: tickets run under A would be attributed to B"
    return before[-1]


def _assert_landed_blocks(rows, attempts, block_s):
    """Each row holds the block its landed attempt READ (_assert_block_of_its_readings; not the block of its stamp: a pause between the two is
    the host's right) and that attempt's start and arm, and the attempt's due reading is no earlier than any attempt refused before it."""
    for r in rows:
        at = _landed_at(attempts, r["block"])
        landed = attempts[at]
        assert landed["dueUtc"], ("a landed attempt without a due reading", r, attempts)
        due = _parse_iso(landed["dueUtc"])
        _assert_block_of_its_readings(r, landed, block_s)
        refused = _refusals(attempts[:at])
        assert not refused or _in_order(refused[-1], due), f"the due reading {due} predates an attempt refused at {refused[-1]}: {r}"
        _assert_row_is_its_attempt(r, landed)
    assert [r["block"] for r in rows] == sorted({r["block"] for r in rows}), rows
    _assert_every_landed_block_has_its_row(rows, attempts)


def _attempt(block, due_s, refused_s=None, start_s=None, chose_s=None):
    """One made line of -SwitchAttemptsFile, its instants in seconds from the window start. Without chose_s the block was chosen on its due
    reading."""
    at = lambda s: iso(T0 + timedelta(seconds=s))
    start = due_s if start_s is None else start_s
    chose = due_s if chose_s is None else chose_s
    return {"block": block, "state": "AB"[block % 2], "choseUtc": at(chose), "choseTicks": round(chose * 10_000_000),
            "dueUtc": at(due_s), "dueTicks": round(due_s * 10_000_000), "startUtc": at(start),
            "endUtc": at(start if refused_s is None else refused_s), "result": "landed" if refused_s is None else "refused"}


def test_the_landed_block_oracle_judges_the_due_reading_not_the_attempt_stamp():
    # sol r1 B3, 0.6 s blocks. Stale: block 3 lands at 2.480, when block 4 is due, after a refusal at 2.390.
    with pytest.raises(AssertionError, match="landed when block 4"):
        _assert_landed_blocks([_log_row(3, 2.480)], [_attempt(3, 2.385, 2.390), _attempt(3, 2.480)], 0.6)
    # correct: the clock was read at 2.390 (block 3) and the driver paused 650 ms before it stamped the attempt at 3.040
    _assert_landed_blocks([_log_row(3, 3.040)], [_attempt(3, 2.350, 2.360), _attempt(3, 2.390, start_s=3.040)], 0.6)
    # a reading taken before the retry loop (never renewed) predates the refusals it sits after
    with pytest.raises(AssertionError, match="predates an attempt refused"):
        _assert_landed_blocks([_log_row(3, 2.300)], [_attempt(3, 1.900, 2.290), _attempt(3, 1.900, start_s=2.300)], 0.6)


def _log_row(block, applied_s, written_s=None):
    at = lambda s: iso(T0 + timedelta(seconds=s))
    written = at(applied_s + 0.005 if written_s is None else written_s)
    return {"utc": written, "block": block, "state": "AB"[block % 2], "count": 1 + block % 2, "windowStartUtc": at(0), "startUtc": at(applied_s),
            "switchWrittenUtc": written, "scheduledStartUtc": at(block * 1.2)}


# every judge of a row by its landed attempt, for 0.6 s blocks: test_r5_A8's, test_r2_A2's and test_r4b_A1's
ROW_JUDGES = {
    "A8": lambda row, attempts: _assert_landed_blocks([row], attempts, 0.6),
    "A2": lambda row, attempts: _assert_applied_log([row], [], 0.6, attempts),
    "A1": lambda row, attempts: _assert_row_is_the_landed_attempt(row, attempts, T0),
}


@pytest.mark.parametrize("judge", ROW_JUDGES)
def test_a_row_stamped_at_another_instant_than_its_landed_attempt_is_refused_on_both_sides(judge):
    # sol r12: refused until 2.300, block 4 landed at 2.410, and its row says 4.500
    attempts = [_attempt(3, 2.290, 2.300), _attempt(4, 2.410)]
    ROW_JUDGES[judge](_log_row(4, 2.410), attempts)
    for stamp in (4.500, 2.411, 2.409, 2.400):
        with pytest.raises(AssertionError, match="is not the start of (the|its) landed attempt"):
            ROW_JUDGES[judge](_log_row(4, stamp), attempts)


@pytest.mark.parametrize("judge", ROW_JUDGES)
def test_the_arms_of_the_row_of_its_landed_attempt_and_of_the_schedule_are_one(judge):
    # sol r12: block 21, both readings 126010000 ticks and .601Z, the attempt says arm A, the row says arm B with count 2
    with pytest.raises(AssertionError, match="the row says arm B with count 2, its landed attempt says arm A, the schedule wants arm B"):
        ROW_JUDGES[judge](_log_row(21, 12.601), [{**_attempt(21, 12.601), "state": "A"}])
    for block, at in ((21, 12.601), (20, 12.001)):     # and every other combination
        for row_arm in "AB":
            for attempt_arm in "AB":
                for count in (1, 2):
                    row, attempt = {**_log_row(block, at), "state": row_arm, "count": count}, {**_attempt(block, at), "state": attempt_arm}
                    if (row_arm, attempt_arm, count) == ("AB"[block % 2], "AB"[block % 2], 1 + block % 2):
                        ROW_JUDGES[judge](row, [attempt])
                        continue
                    told = (f"block {block}: the row says arm {row_arm} with count {count}, its landed attempt says arm {attempt_arm}, "
                            f"the schedule wants arm {'AB'[block % 2]}")
                    with pytest.raises(AssertionError, match=told):
                        ROW_JUDGES[judge](row, [attempt])


# every oracle that is handed all the rows of a window: test_r5_A8's two and test_r2_A2's
WINDOW_JUDGES = {
    "landed": lambda rows, attempts: _assert_landed_blocks(rows, attempts, 0.6),
    "stamps": lambda rows, attempts: _assert_blocks_fit_their_stamps(rows, 0.6, attempts),
    "applied": lambda rows, attempts: _assert_applied_log(
        rows, [{"block": r["block"], "state": "AB"[r["block"] % 2], "utc": r["startUtc"]} for r in rows], 0.6, attempts),
}


@pytest.mark.parametrize("judge", WINDOW_JUDGES)
@pytest.mark.parametrize("kept", [(0, 2), (0, 1), (1, 2)])
def test_a_landed_block_without_its_row_is_refused(judge, kept):
    # sol r13: blocks 0, 1 and 2 of 0.6 s landed at 0.010, 0.610 and 1.210, and the log holds only two of the rows
    starts = {0: 0.010, 1: 0.610, 2: 1.210}
    attempts = [_attempt(block, at) for block, at in starts.items()]
    WINDOW_JUDGES[judge]([_log_row(block, at) for block, at in starts.items()], attempts)
    with pytest.raises(AssertionError, match="a landed block and its row do not pair off"):
        WINDOW_JUDGES[judge]([_log_row(block, starts[block]) for block in kept], attempts)


@pytest.mark.parametrize("judge", ROW_JUDGES)
@pytest.mark.parametrize("block,where,name,value", [
    (1, "attempt", "block", True), (1, "row", "block", True), (0, "row", "count", True), (1, "row", "count", 2.0), (1, "attempt", "block", 1.0),
    (0, "row", "block", False),
])
def test_a_boolean_or_a_fraction_is_no_block_number_and_no_slot_count(judge, block, where, name, value):
    # sol r13: JSON true equals 1 in Python, so all three judges took it
    row, attempt = _log_row(block, 0.610 * block), _attempt(block, 0.610 * block)
    ROW_JUDGES[judge](row, [attempt])
    (row if where == "row" else attempt)[name] = value
    with pytest.raises(AssertionError, match=re.escape(f"{name}={value!r} is not a whole number")):
        ROW_JUDGES[judge](row, [attempt])


def test_a_poll_whose_block_is_a_boolean_is_refused():
    rows = [_log_row(0, 0.010), _log_row(1, 0.610), _log_row(2, 1.210)]
    attempts = [_attempt(0, 0.010), _attempt(1, 0.610), _attempt(2, 1.210)]
    samples = [{"block": 0, "state": "A", "utc": iso(T0 + timedelta(seconds=0.100))},
               {"block": True, "state": "B", "utc": iso(T0 + timedelta(seconds=0.700))}]
    with pytest.raises(AssertionError, match="block=True is not a whole number"):
        _assert_applied_log(rows, samples, 0.6, attempts)


@pytest.mark.parametrize("judge", ROW_JUDGES)
@pytest.mark.parametrize("read_s,name,value_s", [
    (13.100, "startUtc", 12.601),      # sol r13: the attempt starts 499 ms before its own readings
    (12.601, "endUtc", 12.001),        # it ends before it starts
    (12.601, "endUtc", 13.100),        # it ends after the row says the write had returned (12.606)
])
def test_an_attempt_that_its_own_stamps_make_impossible_is_refused(judge, read_s, name, value_s):
    attempt = {**_attempt(21, read_s), "startUtc": iso(T0 + timedelta(seconds=12.601)), "endUtc": iso(T0 + timedelta(seconds=12.601))}
    attempt[name] = iso(T0 + timedelta(seconds=value_s))
    with pytest.raises(AssertionError, match="out of order"):
        ROW_JUDGES[judge](_log_row(21, 12.601), [attempt])


def test_the_stamps_of_a_write_are_refused_exactly_when_two_of_them_are_reversed_by_more_than_a_clock_step():
    # Differential, whole milliseconds: the driver takes chose, due, start, end and written in this order, so no earlier one of them may lie
    # more than CLOCK_STEP after a later one. Every offset from -80 to 80 ms, around the 50 ms edge.
    rng, at, seen = random.Random(1195), lambda ms: iso(T0 + timedelta(milliseconds=ms)), set()
    for _ in range(2000):
        times = [1_000 + rng.choice((-80, -51, -50, -49, 0, 0, 0, 0, 49, 50, 51, 80)) for _ in range(5)]
        chose, due, start, end, written = times
        row = {**_log_row(0, 0.0), "startUtc": at(start), "switchWrittenUtc": at(written)}
        attempt = {**_attempt(0, 0.0), "choseUtc": at(chose), "dueUtc": at(due), "startUtc": at(start), "endUtc": at(end)}
        fine = all(times[i] <= times[j] + 50 for i in range(5) for j in range(i + 1, 5))
        seen.add(fine)
        if fine:
            _assert_row_is_its_attempt(row, attempt)
            continue
        with pytest.raises(AssertionError, match="out of order"):
            _assert_row_is_its_attempt(row, attempt)
    assert seen == {True, False}


@pytest.mark.parametrize("ending", ["revert-fails", "refusal"])
def test_no_attempts_file_is_written_after_a_failed_revert_or_by_a_refusal(tmp_path, me, ending):
    # adversary r14 A1: the append ran while the switch still said count 2 and the driver still lived, so a slow disk prolonged that grant.
    # A2: a refusal writes nothing else.
    w = World(tmp_path, "noattempts", me, pin_ok=ending != "refusal")
    holder = None
    try:
        attempts_file = w.root / "attempts.jsonl"
        if ending == "refusal":
            w.switch.write_text(json.dumps({"state": "REVERTED", "count": 1}), encoding="ascii")
        # an hour-long window: a stalled test thread cannot miss the revert (A16). The driver ends on the stop file, written once the switch is
        # held, or on a block write that the held switch refuses first; either way its revert is refused too
        proc = w.start(1, 0.1, ["-SwitchRetrySeconds", "1", "-SwitchAttemptsFile", str(attempts_file)])
        if ending == "revert-fails":
            holder = _wait(lambda: _hold_live_b(w.switch), 120)
            assert holder, w.text()
            (w.window / "ab-stop").write_text("stop", encoding="ascii")
        assert proc.wait(timeout=90) == {"revert-fails": 4, "refusal": 2}[ending], w.text()
        if holder:
            assert w.receipt()["reason"].startswith("revert-failed"), (w.receipt(), w.text())
            holder.seek(0)
            assert _is_live_b(json.loads(holder.read())), w.text()
        assert not attempts_file.exists(), attempts_file.read_text(encoding="utf-8")
    finally:
        try:
            w.close()     # first: it ends a driver that still runs, while the switch is still held
        finally:
            if holder:
                holder.close()


# adversary r14 A3: one row and one poll, a live child and a moving feed, and one thing in them that no healthy driver writes
UNHEALTHY_RECORDS = {
    "row-stamp": {"row_lines": lambda self: [json.dumps({**_log_row(0, 0.010), "startUtc": "bad"})]},
    "switch-count": {"switch_doc": lambda self: {"state": "B", "count": 1, "block": 0}},
    # sol r15: the right arm and the wrong count, so only the count check refuses it
    "switch-count-of-the-right-arm": {"switch_doc": lambda self: {"state": "A", "count": 2, "block": 0}},
    # sol r15: the row says the write returned 85 ms before it started
    "row-stamps-reversed": {"row_lines": lambda self: [json.dumps(_log_row(0, 0.100, 0.015))]},
    "poll-arm": {"sample_lines": lambda self: [json.dumps({"block": 0, "state": "B", "utc": iso(T0)})]},
    "poll-stamp": {"sample_lines": lambda self: [json.dumps({"block": 0, "state": "A", "utc": None})]},
}


@pytest.mark.parametrize("name", UNHEALTHY_RECORDS)
def test_a_driver_whose_records_do_not_hold_together_is_not_skipped(tmp_path, monkeypatch, name):
    for method, stand_in in UNHEALTHY_RECORDS[name].items():
        monkeypatch.setattr(_SlowDriver, method, stand_in)
    with pytest.raises(AssertionError):
        _live_row_that_may_not_skip(tmp_path, monkeypatch)


def test_a_row_whose_stamps_are_one_clock_step_apart_is_skipped(tmp_path, monkeypatch):
    # the healthy neighbour of "row-stamps-reversed": written 50 ms before the start, which a clock stepped back explains
    monkeypatch.setattr(_SlowDriver, "row_lines", lambda self: [json.dumps(_log_row(0, 0.065, 0.015))])
    with pytest.raises(pytest.skip.Exception):
        _live_row(tmp_path, monkeypatch)


@pytest.mark.parametrize("sample", [
    {"block": 0, "state": "B", "utc": "2026-01-05T00:00:05.200Z"}, {"block": 999, "state": "B", "utc": "2026-01-05T00:00:05.200Z"},
    {"block": 1, "state": "B", "utc": None},
])
def test_every_poll_of_a_finished_window_is_judged(sample):
    # adversary r14 A4: the oracle read only the polls of the block before each row, and never their arm
    rows, attempts = [_log_row(0, 0.010), _log_row(1, 5.500)], [_attempt(0, 0.010), _attempt(1, 5.500)]
    good = {"block": 0, "state": "A", "utc": iso(T0 + timedelta(seconds=5.200))}
    _assert_applied_log(rows, [good], 4.2, attempts)
    with pytest.raises(AssertionError):
        _assert_applied_log(rows, [good, sample], 4.2, attempts)


@pytest.mark.parametrize("judge", WINDOW_JUDGES)
@pytest.mark.parametrize("extra", [
    {"block": 1.5}, {"state": "wrong"}, {"startUtc": "2026-01-05T00:00:10.000Z"}, {"result": "lost"},
    {"block": True, "state": "REVERTED", "choseUtc": None, "choseTicks": None, "dueUtc": None, "dueTicks": None, "startUtc": "bad",
     "endUtc": "bad", "result": "landed"},
])
def test_every_attempt_of_the_record_is_judged_not_only_the_landed_ones(judge, extra):
    # adversary r14 A5: a refused attempt, or the revert, could hold anything
    rows = [_log_row(0, 0.010), _log_row(1, 0.610)]
    attempts = [_attempt(0, 0.010), _attempt(1, 0.605, 0.606), _attempt(1, 0.610)]
    WINDOW_JUDGES[judge](rows, attempts)
    attempts[1] = {**attempts[1], **extra}
    with pytest.raises(AssertionError):
        WINDOW_JUDGES[judge](rows, attempts)


@pytest.mark.parametrize("judge", WINDOW_JUDGES)
def test_the_readings_of_all_attempts_come_from_one_window_start(judge):
    # adversary r14 A6: the first attempt's ticks need a start that lost 0 ticks to the cut, the second's one that lost 1 or more
    rows = [_log_row(0, 0.010), _log_row(1, 0.610)]
    attempts = [{**_attempt(0, 0.010), "choseTicks": 109_999, "dueTicks": 109_999},
                {**_attempt(1, 0.610), "choseTicks": 6_099_999, "dueTicks": 6_099_999}]
    with pytest.raises(AssertionError, match="no one window start renders all the readings"):
        WINDOW_JUDGES[judge](rows, attempts)


@pytest.mark.parametrize("source", [DRIVER.name, MODULE.name])
def test_the_attempts_file_may_not_be_a_source_the_driver_runs(tmp_path, me, source):
    # sol r13: the module beside the driver was accepted as -SwitchAttemptsFile and appended to
    w = World(tmp_path, "ownsource", me)
    try:
        copy = w.root / "copy"
        copy.mkdir()
        shutil.copyfile(DRIVER, copy / DRIVER.name)
        shutil.copyfile(MODULE, copy / MODULE.name)
        target = copy / source
        before = target.read_bytes()
        args = w.args(0.001, 0.01, ["-SwitchAttemptsFile", str(target)])
        args = [str(copy / DRIVER.name) if a == str(DRIVER) else a for a in args]
        out = subprocess.run(args, capture_output=True, text=True, timeout=120)
        assert out.returncode == 2 and "AB_REFUSED reason=path-overlap" in out.stdout, (out.returncode, out.stdout, out.stderr)
        assert target.read_bytes() == before, "the driver appended to its own source"
    finally:
        w.close()


def test_applied_stamp_oracles_reject_a_stale_arm_and_a_refused_attempts_stamp():
    with pytest.raises(AssertionError, match="landed when block 4"):    # block 1 applied at +4.81 s, when block 4 was due
        _assert_blocks_fit_their_stamps([_log_row(0, 0.01), _log_row(1, 4.81), _log_row(6, 7.41)], 1.2,
                                        [_attempt(0, 0.01), _attempt(1, 4.81), _attempt(6, 7.41)])
    with pytest.raises(AssertionError, match="predates an attempt refused"):    # +6.70 s is the start of a retry loop still refused at +7.70 s
        _assert_landed_after_refusals(_log_row(1, 6.70, 7.725), [_attempt(1, 6.70, 6.71), _attempt(1, 7.20, 7.21), _attempt(1, 7.69, 7.70), _attempt(1, 7.72)])
    retried = [_attempt(1, 1.89, 1.90), _attempt(1, 1.93, 1.94), _attempt(3, 3.65, 3.66), _attempt(3, 3.70)]
    assert _assert_landed_after_refusals(_log_row(3, 3.70), retried) == T0 + timedelta(seconds=3.66)


def test_applied_stamp_oracle_accepts_one_start_in_the_same_millisecond_as_the_schedule():
    rows = [_log_row(0, 0.01), _log_row(2, 2.4), _log_row(4, 4.81)]
    samples = [{"block": 0, "state": "A", "utc": iso(T0 + timedelta(seconds=2.23))},
               {"block": 2, "state": "A", "utc": iso(T0 + timedelta(seconds=4.62))}]
    _assert_applied_log(rows, samples, 1.2, [_attempt(0, 0.01), _attempt(2, 2.4), _attempt(4, 4.81)])


def test_a_clock_step_back_of_a_few_ms_does_not_fail_an_in_order_write():
    # sol r1 B1: the host may step its UTC clock back (time sync) between two stamps of an in-order write. 2 ms of it, at each order check.
    rows = [_log_row(0, 0.010, 0.008), _log_row(1, 2.400, 2.410), _log_row(2, 3.000, 3.010)]    # row 0: written reads before start
    samples = [{"block": 0, "state": "A", "utc": iso(T0 + timedelta(seconds=2.402))},
               {"block": 1, "state": "B", "utc": iso(T0 + timedelta(seconds=2.900))}]    # poll after next start
    record = [_attempt(0, 0.009, start_s=0.010), _attempt(1, 2.399, start_s=2.400), _attempt(2, 2.999, start_s=3.000)]
    _assert_applied_log(rows, samples, 1.2, record)
    _assert_landed_after_refusals(_log_row(1, 3.050, 3.055), [_attempt(1, 3.040, 3.052), _attempt(1, 3.050)])    # refusal reads after the landing's start


def test_a_log_that_copies_the_schedule_is_red_however_long_a_poll_stalls():
    # sol r1 B2: blocks 0, 2, 4 of 4.2 s, startUtc copied from the schedule; a 3.7 s stall after each poll's stamp keeps every order check true.
    rows = [_log_row(0, 0.0, 0.030), _log_row(2, 8.4, 8.970), _log_row(4, 16.8, 17.920)]
    samples = [{"block": 0, "state": "A", "utc": iso(T0 + timedelta(seconds=5.230))},
               {"block": 2, "state": "A", "utc": iso(T0 + timedelta(seconds=14.170))}]
    record = [_attempt(0, 0.020, start_s=0.030), _attempt(2, 8.500, start_s=8.960), _attempt(4, 16.900, start_s=17.910)]
    with pytest.raises(AssertionError, match="copies the schedule"):
        _assert_applied_log(rows, samples, 4.2, record)


def test_the_applied_stamp_oracles_judge_by_the_drivers_record_not_by_a_distance_in_time():
    # sol r4 INV-1, 4.2 s blocks: block 2 was due when read at 12.599, and the thread stalled until 16.803 before it stamped the attempt
    _assert_blocks_fit_their_stamps([_log_row(2, 16.803)], 4.2, [_attempt(2, 12.599, start_s=16.803)])
    # sol r4 INV-1: genuine starts that fall in the scheduled milliseconds are starts like any other
    rows = [_log_row(0, 0.020, 0.030), _log_row(2, 8.400, 8.410), _log_row(4, 16.800, 16.810)]
    samples = [{"block": 0, "state": "A", "utc": iso(T0 + timedelta(seconds=5.230))},
               {"block": 2, "state": "A", "utc": iso(T0 + timedelta(seconds=13.620))}]
    _assert_applied_log(rows, samples, 4.2, [_attempt(0, 0.020), _attempt(2, 8.400), _attempt(4, 16.800)])
    # sol r4 INV-2, 0.6 s blocks: a stale block 20 that landed when block 21 was due, 35 ms past the edge
    stale = [_attempt(20, 12.550, 12.575), _attempt(20, 12.635)]
    with pytest.raises(AssertionError, match="landed when block 21"):
        _assert_landed_blocks([_log_row(20, 12.635, 12.645)], stale, 0.6)
    with pytest.raises(AssertionError, match="landed when block 21"):
        _assert_blocks_fit_their_stamps([_log_row(20, 12.635, 12.645)], 0.6, stale)
    # sol r4 INV-2: block 21 read due at 12.601, then the clock stepped back 3 ms before the attempt was stamped at 12.598
    stepped = [_attempt(21, 12.601, start_s=12.598)]
    _assert_landed_blocks([_log_row(21, 12.598, 12.610)], stepped, 0.6)
    _assert_blocks_fit_their_stamps([_log_row(21, 12.598, 12.610)], 0.6, stepped)
    # sol r4 INV-2: the holder lets go at 14.200; the last refused attempt started at 13.970, the one that landed at 14.205
    released = T0 + timedelta(seconds=14.200)
    retried = [_attempt(1, 13.969, 13.974, start_s=13.970), _attempt(1, 14.205)]
    with pytest.raises(AssertionError, match="is not the start of the landed attempt"):
        _assert_row_is_the_landed_attempt(_log_row(1, 13.970, 14.270), retried, released)
    with pytest.raises(AssertionError, match="predates the release"):
        _assert_row_is_the_landed_attempt(_log_row(1, 13.970, 14.270), [_attempt(1, 13.970)], released)
    _assert_row_is_the_landed_attempt(_log_row(1, 14.205, 14.270), retried, released)


def test_a_clock_stepped_back_inside_the_allowance_fails_no_oracle_and_hides_no_stale_block():
    # sol r5 INV-1, 0.6 s blocks: the polling loop reads 12.601 and picks block 21; the clock steps back 3 ms before the due reading at 12.598
    stepped, row = [_attempt(21, 12.598, chose_s=12.601)], _log_row(21, 12.598, 12.610)
    _assert_landed_blocks([row], stepped, 0.6)
    _assert_blocks_fit_their_stamps([row], 0.6, stepped)
    # sol r5 INV-1: refused until 12.607, then 25 ms back during the 10 ms retry sleep: block 20 is due, and lands, at 12.592
    retried, row = [_attempt(20, 12.597, 12.607), _attempt(20, 12.592)], _log_row(20, 12.592)
    refused = _assert_landed_after_refusals(row, retried)
    assert row["block"] >= _block_at(refused - CLOCK_STEP, T0, 0.6), (refused, row)
    _assert_landed_blocks([row], retried, 0.6)
    # sol r5 INV-2: a refusal that ends at 12.610, 15 ms after the write at 12.595 but behind the landed attempt in the record, is no earlier evidence
    later = [_attempt(20, 12.470, 12.480), _attempt(20, 12.500), _attempt(21, 12.605, 12.610)]
    assert _assert_landed_after_refusals(_log_row(20, 12.500, 12.595), later) == T0 + timedelta(seconds=12.480)
    # the allowance is CLOCK_STEP to the tick: 50 ms back passes, one tick more does not
    edge = _attempt(21, 12.551, chose_s=12.601)
    _assert_landed_blocks([_log_row(21, 12.551)], [edge], 0.6)
    for oracle in (lambda r, a: _assert_landed_blocks([r], [a], 0.6), lambda r, a: _assert_blocks_fit_their_stamps([r], 0.6, [a])):
        with pytest.raises(AssertionError, match="lies too far before the choosing one"):
            oracle(_log_row(21, 12.551), {**edge, "choseTicks": edge["choseTicks"] + 1})
        with pytest.raises(AssertionError, match="landed when block 21"):    # a retry that never moved on: chosen in block 20, landed past the edge
            oracle(_log_row(20, 12.635), _attempt(20, 12.635, chose_s=12.550))
        with pytest.raises(AssertionError, match="was chosen on a reading in block 20"):    # no reading of the attempt lies in block 21
            oracle(_log_row(21, 12.598), _attempt(21, 12.590, chose_s=12.598))


@pytest.mark.parametrize("name", ["due", "chose"])
def test_an_attempt_whose_two_forms_of_one_reading_differ_is_refused_and_both_are_named(name):
    # sol r5 LR-01: the text says 12.635 (block 21), the ticks say 12.599 (block 20): one of them hides a stale block
    lying = {**_attempt(20, 12.599), name + "Utc": iso(T0 + timedelta(seconds=12.635))}
    both = f"{name}Utc=2026-01-05T00:00:12.635Z and {name}Ticks=125990000 are not one reading"
    with pytest.raises(AssertionError, match=re.escape(both)):
        _assert_landed_blocks([_log_row(20, 12.599)], [lying], 0.6)
    with pytest.raises(AssertionError, match=re.escape(both)):
        _assert_blocks_fit_their_stamps([_log_row(20, 12.599)], 0.6, [lying])


def test_the_two_forms_of_a_reading_agree_exactly_when_some_window_start_gives_both():
    # Property, whole numbers only. The driver cuts window start and reading to the millisecond; the record keeps the cut start, not the part
    # under 1 ms it lost. So a text n ms after the start fits t ticks exactly when some lost part 0..9999 gives it: t // MS <= n <= (t + 9999) // MS.
    rng, width = random.Random(1195), 6_000_000    # 0.6 s blocks
    near = [block * width + d for block in (1, 20, 21, 35) for d in (-10_001, -10_000, -9_999, -1, 0, 1, 9_999, 10_000, 10_001)]
    for ticks in near + [rng.randrange(1, 40 * width) for _ in range(400)]:
        for lost in (0, 1, 9_999, rng.randrange(10_000)):
            told = (lost + ticks) // TICK_MS
            for n in range(told - 3, told + 4):
                made = {"dueUtc": iso(T0 + timedelta(milliseconds=n)), "dueTicks": ticks}
                fits = ticks // TICK_MS <= n <= (ticks + 9_999) // TICK_MS
                assert fits or n != told, (ticks, lost, n)    # what the driver writes always fits
                if fits:
                    assert _reading(made, "due", T0) == ticks, (ticks, lost, n)
                    continue
                with pytest.raises(AssertionError, match="are not one reading"):
                    _reading(made, "due", T0)


def _pair(chose, due, chose_ms, due_ms):
    """A made attempt of two readings: their ticks, and their texts as milliseconds after the window start."""
    return {"choseUtc": iso(T0 + timedelta(milliseconds=chose_ms)), "choseTicks": chose,
            "dueUtc": iso(T0 + timedelta(milliseconds=due_ms)), "dueTicks": due}


def test_no_healthy_pair_of_readings_is_refused_on_either_side_of_a_millisecond_or_block_edge():
    rng = random.Random(1195)
    edges = [block * width for width in (1_200_000, 6_000_000, 42_000_000) for block in (1, 20, 21, 35)]
    near = [edge + d for edge in edges for d in (-10_001, -10_000, -9_999, -1, 0, 1, 9_999, 10_000, 10_001)]
    for chose in near:
        for due in [chose + d for d in (-500_000, -10_001, -10_000, -9_999, -1, 0, 1, 9_999, 10_000, 10_001, 170_000_000)]:
            for lost in (0, 1, 9_999, rng.randrange(10_000)):
                made = _pair(chose, due, (lost + chose) // TICK_MS, (lost + due) // TICK_MS)
                assert _readings(made, T0) == (chose, due), (chose, due, lost)


def test_a_pair_of_readings_is_refused_exactly_when_no_window_start_renders_both():
    # Differential: the oracle here tries, one by one, every part under 1 ms that the cut of the window start can have lost.
    rng, width, seen = random.Random(8), 6_000_000, set()
    near = [block * width + d for block in (1, 20, 35) for d in (-10_000, -1, 0, 1, 9_999)]
    for _ in range(600):
        chose = rng.choice(near + [rng.randrange(20_000, 40 * width)])
        due = chose + rng.choice((-10_000, -9_999, -1, 0, 0, 1, 9_999, 10_000, rng.randrange(-20_000, 20_000)))
        chose_ms, due_ms = chose // TICK_MS + rng.randrange(-1, 3), due // TICK_MS + rng.randrange(-1, 3)
        fits = any((lost + chose) // TICK_MS == chose_ms and (lost + due) // TICK_MS == due_ms for lost in range(TICK_MS))
        made = _pair(chose, due, chose_ms, due_ms)
        seen.add(fits)
        if fits:
            assert _readings(made, T0) == (chose, due), (chose, due, chose_ms, due_ms)
            continue
        with pytest.raises(AssertionError, match="are not one reading|no one window start renders"):
            _readings(made, T0)
    assert seen == {True, False}


@pytest.mark.parametrize("chose_text,due_text", [(12.599, 12.600), (12.600, 12.599)])
def test_two_readings_that_no_one_window_start_renders_are_refused_by_both_oracles(chose_text, due_text):
    # sol r8 LR-01: both readings are 12.5999999 s. A text of 12.599 means the start lost 0 ticks, a text of 12.600 that it lost 1 or more.
    chose_utc, due_utc = iso(T0 + timedelta(seconds=chose_text)), iso(T0 + timedelta(seconds=due_text))
    lying = {**_attempt(20, 12.599), "choseTicks": 125_999_999, "dueTicks": 125_999_999, "choseUtc": chose_utc, "dueUtc": due_utc}
    both = f"no one window start renders choseUtc={chose_utc} with choseTicks=125999999 and dueUtc={due_utc} with dueTicks=125999999"
    with pytest.raises(AssertionError, match=re.escape(both)):
        _assert_landed_blocks([_log_row(20, 12.599)], [lying], 0.6)
    with pytest.raises(AssertionError, match=re.escape(both)):
        _assert_blocks_fit_their_stamps([_log_row(20, 12.599)], 0.6, [lying])


@pytest.mark.parametrize("name", ["due", "chose"])
def test_ticks_that_are_not_a_whole_number_are_refused_by_name(name):
    # sol r8: 125999999.9 in either field passed the reader and both oracles
    made = {**_attempt(20, 12.599), name + "Ticks": 125_999_999.9}
    told = re.escape(f"{name}Ticks=125999999.9 is not a whole number of ticks")
    with pytest.raises(AssertionError, match=told):
        _attempt_lines(json.dumps(made) + "\n")
    with pytest.raises(AssertionError, match=told):
        _assert_landed_blocks([_log_row(20, 12.599)], [made], 0.6)
    with pytest.raises(AssertionError, match=told):
        _assert_blocks_fit_their_stamps([_log_row(20, 12.599)], 0.6, [made])
    for other in (125_999_999.0, "125999999", True):
        with pytest.raises(AssertionError, match="is not a whole number of ticks"):
            _attempt_lines(json.dumps({**made, name + "Ticks": other}) + "\n")


def test_a_row_whose_utc_is_not_the_written_instant_is_refused():
    # sol r5: started 9.000, written 9.010, while `utc` holds the scheduled 8.400
    row, record = _log_row(2, 9.000, 9.010), [_attempt(2, 9.000)]
    _assert_applied_log([row], [], 4.2, record)
    with pytest.raises(AssertionError, match="utc is not when the switch was written"):
        _assert_applied_log([{**row, "utc": iso(T0 + timedelta(seconds=8.400))}], [], 4.2, record)


def test_the_attempts_reader_takes_only_the_stamps_and_the_line_ends_the_driver_writes():
    line = json.dumps(_attempt(20, 12.599))
    assert _attempt_lines(line + "\n" + line + "\n") == [_attempt(20, 12.599)] * 2
    for text in (line + "\x0b" + line + "\n", line + "\r\n", line, line + "\n\n", ""):
        with pytest.raises(AssertionError, match="not the attempts writer's lines"):
            _attempt_lines(text)
    for stamp in ("2026-01-05T00:00:12.599000Z", "2026-01-05T00:00:12Z", "2026-01-05T00:00:12.599", "2026-01-05T00:00:12.599Z\n"):
        with pytest.raises(AssertionError, match="not a stamp of the driver"):
            _parse_iso(stamp)


# A stand-in for the module's writer, appended to a COPY of the module: a write of the attempts file blocks for 2 s. What the window looks
# like when the write begins is noted first, and the memory probe turns healthy while it blocks (a dip that ends during the write).
_BLOCKING_ATTEMPTS_WRITER = r"""
$script:realWriter = ${function:Write-HeavySlotAbFile}
function Write-HeavySlotAbFile {
    param([string]$Path, [string]$Text, [switch]$Append)
    if ($Path -like '*attempts.jsonl') {
        $dir = Split-Path -Parent $Path
        $samples = Join-Path $dir 'window\ab-samples.jsonl'
        $seen = @{ utc = [DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ss.fffZ'); samples = $(if (Test-Path $samples) { @(Get-Content $samples).Count } else { 0 })
                   receipt = (Test-Path (Join-Path $dir 'window\ab-receipt.json')); state = (Get-Content (Join-Path $dir 'switch.json') -Raw | ConvertFrom-Json).state }
        [IO.File]::AppendAllText((Join-Path $dir 'writer.jsonl'), (($seen | ConvertTo-Json -Compress) + "`n"))
        Start-Sleep -Seconds 2
        [IO.File]::WriteAllText((Join-Path $dir 'memory.json'), '{"freeCommitGB": 70, "freePhysGB": 60}')
    }
    & $script:realWriter -Path $Path -Text $Text -Append:$Append
}
Export-ModuleMember -Function Write-HeavySlotAbFile
"""


def test_an_attempts_writer_that_blocks_changes_no_stamp_no_poll_and_no_verdict(tmp_path, me):
    # sol r4 INV-3: the write sat inside Set-Switch, so a slow disk moved switchWrittenUtc and the first poll past a short memory dip, and
    # an abort became DONE. Low memory is there from the start and ends only while the writer blocks: the verdict must be the abort.
    w = World(tmp_path, "slowwriter", me)
    try:
        standin = w.root / "standin"
        standin.mkdir()
        shutil.copyfile(DRIVER, standin / DRIVER.name)
        (standin / MODULE.name).write_text(MODULE.read_text(encoding="ascii") + _BLOCKING_ATTEMPTS_WRITER, encoding="ascii")
        w.set_memory(70.0, 1.0)    # physical memory under the floor; free commit stays above the preflight floor
        attempts_file = w.root / "attempts.jsonl"
        # 30-minute blocks: no block edge falls into the run however late the second poll comes, the one that aborts
        args = w.args(1, 30, ["-SwitchAttemptsFile", str(attempts_file)])
        args = [str(standin / DRIVER.name) if a == str(DRIVER) else a for a in args]
        out = subprocess.run(args, capture_output=True, text=True, timeout=120)
        assert out.returncode == 3, (out.returncode, out.stdout, out.stderr)
        assert w.receipt()["reason"].startswith("low-memory"), (w.receipt(), out.stdout)
        calls = [json.loads(line) for line in (w.root / "writer.jsonl").read_text(encoding="utf-8").splitlines()]
        assert len(calls) == 1, ("the attempts file is written once, as the driver ends", calls)
        assert calls[0]["receipt"] is True and calls[0]["state"] == "REVERTED", ("written before the verdict and the revert", calls)
        assert calls[0]["samples"] == len(w.samples()) == 2, ("a poll ran after the write", calls, w.samples())
        assert all(_in_order(_parse_iso(r["switchWrittenUtc"]), _parse_iso(calls[0]["utc"])) for r in w.blocks()), (w.blocks(), calls)
        # a reader can refuse one write and the retry lands it, so only the landed attempts are counted: block 0 with A, then the revert
        attempts = _switch_attempts(attempts_file, w.receipt()["driverPid"])
        landed = [(a["block"], a["state"]) for a in attempts if a["result"] == "landed"]
        assert landed == [(0, "A"), (0, "REVERTED")], attempts
    finally:
        w.close()


def test_the_attempts_seam_writes_once_after_the_retry_loop_and_never_changes_its_outcome(tmp_path):
    # sol r1 B4: a diagnostic inside the retry loop can block (an undrained pipe) past the budget and turn a success into a give-up. Set-Switch
    # and its attempts writer are cut out of the driver; a diagnostic (a stderr line, the seam's file write, which then throws) is swept from
    # 0 to twice the 1 s budget. sol r4: the module's retry rule is replaced by a count of writes, so no expected number rests on a live clock.
    delays = range(0, 2001, 250)
    out = _driver_cut(tmp_path, "\n".join([
        ". ([scriptblock]::Create((Get-DriverFunction 'Set-Switch')))",
        ". ([scriptblock]::Create((Get-DriverFunction 'Write-SwitchAttempts')))",
        ". ([scriptblock]::Create((Get-DriverFunction 'Test-PathThroughLink')))",
        ". ([scriptblock]::Create((Get-DriverFunction 'Get-IsoUtc')))",
        "function Test-HeavySlotAbRetryMayStart([DateTime]$Now, [DateTime]$GiveUp, [double]$MaxJitterMs) { return $script:writes -lt 8 }",
        "Add-Type -TypeDefinition 'public class SlowWriter : System.IO.TextWriter { public static int Ms; public override System.Text.Encoding Encoding { get { return System.Text.Encoding.UTF8; } } public override void WriteLine(string s) { System.Threading.Thread.Sleep(Ms); } }'",
        "[Console]::SetError([SlowWriter]::new())",
        "$inv = [Globalization.CultureInfo]::InvariantCulture",
        "$SwitchRetrySeconds = 1.0; $SwitchPath = 'unused'; $SwitchAttemptsFile = 'unused'; $ReportSwitchRefusals = $true; $script:blockSec = 0",
        "function New-SwitchText { return 'x' }",
        "function Write-AtomicText([string]$Path, [string]$Text) { $script:writes++; if ($script:writes -le $script:refuse) { throw 'a reader holds the switch' } }",
        "function Write-HeavySlotAbFile([string]$Path, [string]$Text, [switch]$Append) {",
        "    $script:seam += ('[{0} writes, {1} rows]' -f $script:writes, @($Text.TrimEnd([char]10).Split([char]10)).Count)",
        "    Start-Sleep -Milliseconds $script:delay; throw 'the diagnostic disk is gone'",
        "}",
        "foreach ($d in " + ", ".join(str(d) for d in delays) + ") {",
        "    $script:delay = $d; [SlowWriter]::Ms = $d",
        "    foreach ($n in 3, 100000) {",
        "        $script:refuse = $n; $script:writes = 0; $script:seam = ''; $script:switchAttempts = New-Object System.Collections.Generic.List[object]",
        "        try { Set-Switch 'REVERTED' 1 -1; $r = 'returned' } catch { $r = 'threw ' + $_.Exception.Message }",
        "        $inside = $script:seam; Write-SwitchAttempts",
        "        Write-Output ('{0}|{1}|{2}|{3}' -f $r, $script:writes, $inside, $script:seam)",
        "    }",
        "}",
    ]))
    assert out.returncode == 0, out.stdout + out.stderr
    lines = out.stdout.strip().splitlines()
    assert len(lines) == 2 * len(delays), out.stdout + out.stderr
    for delay, won, lost in zip(delays, lines[::2], lines[1::2]):
        assert won == "returned|4||[4 writes, 4 rows]", (delay, out.stdout, out.stderr)    # nothing is written inside Set-Switch
        # given up: the switch write's own error comes out, and the one diagnostic write comes after the last attempt, with one row per attempt
        result, writes, inside, seam = lost.split("|")
        assert result == "threw a reader holds the switch" and writes == "8" and inside == "", (delay, out.stdout, out.stderr)
        assert seam == f"[{writes} writes, {writes} rows]", (delay, out.stdout, out.stderr)


def test_recording_a_refused_attempt_never_moves_its_retry_decision(tmp_path):
    # adversary r17 A1: the record was made before the retry rule was asked, so the time it took could end a window. Set-Switch is cut out of the
    # driver on the simulated clock, with a record that costs time and a jitter at its minimum, and swept over budget x write time x record cost
    # against the same run with no record. The last line is the finding's own input: held until 13 ms, 8 ms writes, 50 ms budget, 3 ms record.
    costs, writes, budgets = (0.5, 1, 2, 3, 5, 10, 50), (0, 8, 30), (50, 100, 1000)
    jitters = (0, 15, 29)    # r18 A1: every jitter; the rule asked after the sleep is swept by the test of records shorter than the pause
    out = _driver_cut(tmp_path, "\n".join([
        "Add-Type -TypeDefinition '" + _SIM_CLOCK + " public class CostList { public long Cost; public void Add(object o) { Sim.Work(Cost); } }"
        " public class NoJitter { public static int Add; public int Next(int low, int high) { return low + Add; } }'",
        "$fn = (Get-DriverFunction 'Set-Switch').Replace('[DateTime]::UtcNow', '[Sim]::Read()').Replace('New-Object System.Random', '[NoJitter]::new()')",
        ". ([scriptblock]::Create($fn))",
        "$SwitchPath = 'unused'; $script:blockSec = 0",
        "function New-SwitchText { return 'x' }",
        "function Write-AtomicText([string]$Path, [string]$Text) { [Sim]::Work($script:writeTicks); if ([Sim]::Held()) { throw 'a reader holds the switch' } }",
        "function Start-Sleep([int]$Milliseconds) { [Sim]::Nap($Milliseconds) }",
        "function Test-HeavySlotAbRetryMayStart([DateTime]$Now, [DateTime]$GiveUp, [double]$MaxJitterMs) {",
        "    $may = HeavySlotAb\\Test-HeavySlotAbRetryMayStart -Now $Now -GiveUp $GiveUp -MaxJitterMs $MaxJitterMs",
        "    $script:asked.Add(('{0}:{1}' -f [Sim]::True, $may)); return $may",
        "}",
        "function Invoke-Case($HeldUntil, $Cost, [bool]$On) {",
        "    [Sim]::True = 0; [Sim]::HoldFrom = 0; [Sim]::HoldTo = $HeldUntil",
        "    $list = [CostList]::new(); $list.Cost = [long](10000 * $Cost)",
        "    $script:switchAttempts = if ($On) { $list } else { $null }",
        "    $script:asked = New-Object System.Collections.Generic.List[string]",
        "    try { Set-Switch 'REVERTED' 1 -1; $r = 'returned' } catch { $r = 'threw' }",
        "    return $r",
        "}",
        "foreach ($budget in " + ", ".join(map(str, budgets)) + ") { foreach ($write in " + ", ".join(map(str, writes)) + ") { foreach ($cost in " + ", ".join(map(str, costs)) + ") {",
        "  foreach ($jitter in " + ", ".join(map(str, jitters)) + ") {",
        "    $SwitchRetrySeconds = $budget / 1000.0; $script:writeTicks = 10000 * $write; [NoJitter]::Add = $jitter",
        "    $null = Invoke-Case ([long]::MaxValue) $cost $false; $off = ($script:asked | Select-Object -First 1) -join ','",
        "    $null = Invoke-Case ([long]::MaxValue) $cost $true; $on = ($script:asked | Select-Object -First 1) -join ','",
        "    Write-Output ('{0}|{1}|{2}|{3}|{4}|{5}' -f $budget, $write, $cost, $off, $on, $jitter)",
        "} } } }",
        "$SwitchRetrySeconds = 0.05; $script:writeTicks = 80000; [NoJitter]::Add = 0",
        "Write-Output ('{0}|{1}' -f (Invoke-Case 130000 3 $false), (Invoke-Case 130000 3 $true))",
        "[NoJitter]::Add = 29",    # r18 A1's input: held until 40 ms, 8 ms writes, 50 ms budget, a 39 ms pause, 3 ms record
        "Write-Output ('{0}|{1}' -f (Invoke-Case 400000 3 $false), (Invoke-Case 400000 3 $true))",
    ]))
    assert out.returncode == 0, out.stdout + out.stderr
    lines = out.stdout.strip().splitlines()
    assert len(lines) == len(budgets) * len(writes) * len(costs) * len(jitters) + 2, out.stdout + out.stderr
    assert lines[-2:] == ["returned|returned"] * 2, ("the two findings' inputs, with no record|with one", lines[-2:])
    moved = [line for line in lines[:-2] if line.split("|")[3] != line.split("|")[4]]
    assert not moved, ("budget|write ms|record ms|the first attempt's rules with no record|with one|jitter", moved[:20])


# A stand-in for the module's writer: when the attempts file is written it notes which of the window's three holds are still taken.
_OWNERSHIP_PROBE_WRITER = r"""
$script:realWriter = ${function:Write-HeavySlotAbFile}
function Write-HeavySlotAbFile {
    param([string]$Path, [string]$Text, [switch]$Append, [switch]$New)
    if ($Path -like '*attempts.jsonl') {
        $dir = Split-Path -Parent $Path
        $taken = foreach ($lock in (Join-Path $dir 'switch.json.lock'), (Join-Path $dir 'window\ab-window.lock')) {
            try { [IO.File]::Open($lock, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None).Dispose(); $false } catch { $true }
        }
        $m = $null
        $seen = @{ switchLock = $taken[0]; windowLock = $taken[1]; mutex = [Threading.Mutex]::TryOpenExisting('@MUTEX@', [ref]$m) }
        if ($m) { $m.Dispose() }
        [IO.File]::WriteAllText((Join-Path $dir 'holds.json'), ($seen | ConvertTo-Json -Compress))
    }
    $more = @{}; if ($New) { $more['New'] = $true }      # passed on only when asked for, so the probe stands in front of either writer
    & $script:realWriter -Path $Path -Text $Text -Append:$Append @more
}
Export-ModuleMember -Function Write-HeavySlotAbFile
"""


# The window of the ownership tests is ended by a stop file that is there from the start, never by its own end: the first poll makes the first
# switch attempt and then ends it, however long the host pauses (sol r17: a 3.6 s window could end before any attempt).
OWNERSHIP = {"hours": 1.0, "block_minutes": 0.5}


def _standin_driver(w, writer: str, pause_ms: int = 0) -> list:
    """A copy of the driver beside a module copy that ends in `writer`, run to a stop file. `pause_ms` holds the host right after the window
    clock starts. Returns the arguments (the attempts file is w.root / attempts.jsonl)."""
    standin = w.root / "standin"
    standin.mkdir()
    anchor = "$blockLen = [TimeSpan]::FromMinutes($BlockMinutes)"
    text = DRIVER.read_text(encoding="ascii")
    assert text.count(anchor) == 1
    if pause_ms:
        text = text.replace(anchor, f"Start-Sleep -Milliseconds {pause_ms}; {anchor}")
    (standin / DRIVER.name).write_text(text, encoding="ascii")
    (standin / MODULE.name).write_text(MODULE.read_text(encoding="ascii") + writer, encoding="ascii")
    w.window.mkdir()
    (w.window / "ab-stop").write_text("stop", encoding="ascii")
    args = w.args(OWNERSHIP["hours"], OWNERSHIP["block_minutes"], ["-SwitchAttemptsFile", str(w.root / "attempts.jsonl")])
    return [str(standin / DRIVER.name) if a == str(DRIVER) else a for a in args]


@pytest.mark.parametrize("pause_ms", [0, 7_200])    # sol r17: 7.2 s is twice the 3.6 s window this test once had
def test_the_attempts_file_is_written_after_the_window_is_let_go(tmp_path, me, pause_ms):
    # adversary r17 A2: the append came before the mutex and the two locks were released, so a stalled write kept a finished window taken.
    w = World(tmp_path, "letgo", me)
    try:
        args = _standin_driver(w, _OWNERSHIP_PROBE_WRITER.replace("@MUTEX@", w.mutex), pause_ms)
        out = subprocess.run(args, capture_output=True, text=True, timeout=120)
        assert out.returncode == 3 and w.receipt()["reason"] == "stop-file", (out.returncode, out.stdout, out.stderr)
        assert json.loads((w.root / "holds.json").read_text(encoding="utf-8")) == {"switchLock": False, "windowLock": False, "mutex": False}
        assert _switch_attempts(w.root / "attempts.jsonl", w.receipt()["driverPid"]), "the attempts were not written"
    finally:
        w.close()


def test_the_ownership_window_has_its_attempt_wherever_the_host_pauses(tmp_path):
    # The same window on the simulated clock (the stop file is stopRows=1), one pause of 0 to 25 s every 100 ms at its start, and longer
    # pauses a little into it: there is always a landed attempt to write, so the live test above has a file to read.
    params = {"Hours": OWNERSHIP["hours"], "BlockMinutes": OWNERSHIP["block_minutes"], "PollSeconds": POLL, "SwitchAttemptsFile": "unused"}
    pauses = [(0, length) for length in range(0, 25_001, 100)] + [(at, length) for at in (1, 300, 600) for length in (3_700, 600_000)]
    runs = _simulate(tmp_path, [{"params": params, "stopRows": 1, "pauseAt": at, "pauseFor": length} for at, length in pauses])
    for pause, run in zip(pauses, runs):
        assert run["problem"] == "" and run["reason"] == "stop-file", (pause, run)
        assert any(a["result"] == "landed" for a in _attempt_lines(run["attempts"])), (pause, run)


# A stand-in for the module's writer: another run makes the attempts file after this run's preflight and before its write.
_FOREIGN_WRITER = r"""
$script:realWriter = ${function:Write-HeavySlotAbFile}
function Write-HeavySlotAbFile {
    param([string]$Path, [string]$Text, [switch]$Append, [switch]$New)
    if ($Path -like '*attempts.jsonl') {
        # the other run's record: compatible in every field but the writer
        [IO.File]::WriteAllText($Path, ($Text -replace '"driverPid":\d+', ('"driverPid":{0}' -f ($PID + 4))))
    }
    $more = @{}; if ($New) { $more['New'] = $true }
    & $script:realWriter -Path $Path -Text $Text -Append:$Append @more
}
Export-ModuleMember -Function Write-HeavySlotAbFile
"""


def test_an_attempts_file_another_run_made_after_the_preflight_is_not_this_runs_evidence(tmp_path, me):
    # sol r17: CreateNew kept this run from adding to the other run's file, and the reader then took that file as this run's record.
    w = World(tmp_path, "foreign", me)
    try:
        out = subprocess.run(_standin_driver(w, _FOREIGN_WRITER), capture_output=True, text=True, timeout=120)
        assert out.returncode == 3 and w.receipt()["reason"] == "stop-file", (out.returncode, out.stdout, out.stderr)
        with pytest.raises(AssertionError, match="of another run"):
            _switch_attempts(w.root / "attempts.jsonl", w.receipt()["driverPid"])
    finally:
        w.close()


@pytest.mark.parametrize("pid", [None, 41, "42", 42.0, True])
def test_an_attempts_line_that_another_writer_or_none_signed_is_refused(tmp_path, pid):
    path = tmp_path / "attempts.jsonl"
    mine = json.dumps({**_attempt(0, 0.010), "driverPid": 42}) + "\n"
    path.write_bytes(mine.encode("ascii"))
    assert len(_switch_attempts(path, 42)) == 1
    other = _attempt(1, 0.610) if pid is None else {**_attempt(1, 0.610), "driverPid": pid}
    path.write_bytes((mine + json.dumps(other) + "\n").encode("ascii"))    # one line of the two is enough
    with pytest.raises(AssertionError, match="of another run"):
        _switch_attempts(path, 42)


def test_a_mapped_drive_is_refused_before_anything_under_it_is_read(tmp_path):
    # sol r17: the name of a mapped drive was resolved (which reads the share) before its root said it is one. The driver's own preflight
    # statement runs, with the drive type and the walk for links as seams: (given, what the walk answers, the refusal, walks).
    cases = [(r"Z:\attempts.jsonl", "$false", "attempts-file-not-local", 0), (r"\\host\share\attempts.jsonl", "$false", "attempts-file-not-local", 0),
             (r"C:\ab\attempts.jsonl", "$true", "attempts-file-through-link", 1), ("   ", "$false", "attempts-file-unusable", 0),
             (r"C:\ab\attempts.jsonl", "$false", None, 1)]
    out = _driver_cut(tmp_path, "\n".join([
        "$check = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.IfStatementAst] -and $n.Clauses[0].Item1.Extent.Text -eq '$SwitchAttemptsFile' -and $n.Extent.Text.Contains('attempts-file-not-local') }, $true)",
        ". ([scriptblock]::Create((Get-DriverFunction 'Test-NetworkPath')))",
        "function Get-PathDriveType([string]$Root) { if ($Root -like 'Z:*') { return [IO.DriveType]::Network }; return [IO.DriveType]::Fixed }",
        "function Test-PathThroughLink([string]$p) { $script:walked++; return $script:answer }",
        "function Write-Refused([string]$Reason) { throw $Reason }",
        *[f"$SwitchAttemptsFile = '{given}'; $script:answer = {answer}; $script:walked = 0\n"
          "try { . ([scriptblock]::Create($check.Extent.Text)); $r = 'accepted' } catch { $r = $_.Exception.Message }\n"
          "Write-Output ('{0}|{1}' -f $r, $script:walked)" for given, answer, _, _ in cases],
    ]))
    assert out.returncode == 0, out.stdout + out.stderr
    wanted = [f"{f'{reason} ({given})' if reason else 'accepted'}|{walks}" for given, _, reason, walks in cases]
    assert out.stdout.strip().splitlines() == wanted, out.stdout + out.stderr
    # (the walk is a seam too)
    # the seam stands for the drive's type only: the real one answers for this machine's own drive
    real = _driver_cut(tmp_path, "\n".join([
        ". ([scriptblock]::Create((Get-DriverFunction 'Get-PathDriveType')))",
        ". ([scriptblock]::Create((Get-DriverFunction 'Test-NetworkPath')))",
        f"Write-Output (Test-NetworkPath '{tmp_path}')",
    ]))
    assert real.stdout.strip() == "False", real.stdout + real.stderr


def test_a_directory_that_became_a_link_after_the_preflight_is_not_written_through(tmp_path):
    # r18 A3: the preflight's look is old by the time the window ends. The driver's own writer runs on a path that is a junction by now.
    real, link = tmp_path / "real", tmp_path / "link"
    real.mkdir()
    out = _driver_cut(tmp_path, "\n".join([
        f"$null = New-Item -ItemType Junction -Path '{link}' -Target '{real}'",
        ". ([scriptblock]::Create((Get-DriverFunction 'Test-PathThroughLink')))",
        ". ([scriptblock]::Create((Get-DriverFunction 'Write-SwitchAttempts')))",
        ". ([scriptblock]::Create((Get-DriverFunction 'Get-IsoUtc')))",
        "$inv = [Globalization.CultureInfo]::InvariantCulture; $script:windowStart = [DateTime]::UtcNow",
        "$script:switchAttempts = New-Object System.Collections.Generic.List[object]",
        "$script:switchAttempts.Add(@{ chose = $null; due = $null; block = 0; state = 'A'; start = $script:windowStart; end = $script:windowStart; result = 'landed' })",
        f"$SwitchAttemptsFile = '{link / 'attempts.jsonl'}'; Write-SwitchAttempts",
        f"$through = Test-Path -LiteralPath '{real / 'attempts.jsonl'}'",
        f"$SwitchAttemptsFile = '{real / 'attempts.jsonl'}'; Write-SwitchAttempts",
        "Write-Output ('{0}|{1}' -f $through, (Test-Path -LiteralPath $SwitchAttemptsFile))",
    ]))
    assert out.returncode == 0, out.stdout + out.stderr
    assert out.stdout.strip() == "False|True", out.stdout + out.stderr


def test_a_record_shorter_than_the_pause_moves_no_retry_start_and_no_result(tmp_path):
    # r18 second pass A1: the record delayed the NEXT attempt, which could then start at the deadline, or find no retry left. Set-Switch runs on
    # the simulated clock with and without a record, swept over budget x write time x release x jitter x record cost (every cost below the
    # 10 ms minimum pause): the starts of all attempts and the result are the same. The two inputs of the finding are in the grid.
    budgets, writes, releases, jitters, costs = (50, 89, 200), (0, 8), (20, 40, 52, 70, 120, 300), (0, 10, 29), (1, 3, 9)
    out = _driver_cut(tmp_path, "\n".join([
        "Add-Type -TypeDefinition '" + _SIM_CLOCK + " public class CostList { public long Cost; public void Add(object o) { Sim.Work(Cost); } }"
        " public class Jit { public static int Add; public int Next(int low, int high) { return Add; } }'",
        "$fn = (Get-DriverFunction 'Set-Switch').Replace('[DateTime]::UtcNow', '[Sim]::Read()').Replace('New-Object System.Random', '[Jit]::new()')",
        ". ([scriptblock]::Create($fn))",
        "$SwitchPath = 'unused'; $script:blockSec = 0",
        "function New-SwitchText { return 'x' }",
        "function Write-AtomicText([string]$Path, [string]$Text) { $script:starts.Add([Sim]::True); [Sim]::Work($script:writeTicks); if ([Sim]::Held()) { throw 'held' } }",
        "function Start-Sleep([int]$Milliseconds) { [Sim]::Nap($Milliseconds) }",
        "function Invoke-Case($Release, $Cost, [bool]$On) {",
        "    [Sim]::True = 0; [Sim]::HoldFrom = 0; [Sim]::HoldTo = 10000 * $Release",
        "    $list = [CostList]::new(); $list.Cost = 10000 * $Cost",
        "    $script:switchAttempts = if ($On) { $list } else { $null }",
        "    $script:starts = New-Object System.Collections.Generic.List[long]",
        "    try { Set-Switch 'REVERTED' 1 -1; $r = 'returned' } catch { $r = 'threw' }",
        "    return ('{0} {1}' -f $r, (@($script:starts | ForEach-Object { [long][Math]::Round($_ / 10000.0) }) -join ','))",
        "}",
        "foreach ($budget in " + ", ".join(map(str, budgets)) + ") { foreach ($write in " + ", ".join(map(str, writes)) + ") {",
        "  foreach ($release in " + ", ".join(map(str, releases)) + ") { foreach ($jit in " + ", ".join(map(str, jitters)) + ") { foreach ($cost in " + ", ".join(map(str, costs)) + ") {",
        "    $SwitchRetrySeconds = $budget / 1000.0; $script:writeTicks = 10000 * $write; [Jit]::Add = $jit",
        "    Write-Output ('{0}|{1}|{2}|{3}|{4}|{5}|{6}' -f $budget, $write, $release, $jit, $cost, (Invoke-Case $release $cost $false), (Invoke-Case $release $cost $true))",
        "} } } } }",
    ]))
    assert out.returncode == 0, out.stdout + out.stderr
    lines = out.stdout.strip().splitlines()
    assert len(lines) == len(budgets) * len(writes) * len(releases) * len(jitters) * len(costs), out.stdout + out.stderr
    moved = [line for line in lines if line.split("|")[5] != line.split("|")[6]]
    assert not moved, ("budget|write|release|jitter|cost|with no record|with one", moved[:20])
    assert {line.split("|")[5].split()[0] for line in lines} == {"returned", "threw"}


def test_the_record_of_an_attempt_moves_no_written_stamp_and_a_record_that_throws_changes_no_rewrite(tmp_path):
    # r18 A2 and A6: the record stood between the write and its stamp, and inside the write's try. Set-Switch runs on the simulated clock with a
    # record that costs 300 ms, then with one that throws: the stamp is the 2 ms the write took, and a landed write stays one write.
    out = _driver_cut(tmp_path, "\n".join([
        "Add-Type -TypeDefinition '" + _SIM_CLOCK + " public class CostList { public void Add(object o) { Sim.Work(3000000); } }"
        " public class FullList { public void Add(object o) { throw new System.OutOfMemoryException(); } }'",
        "$fn = (Get-DriverFunction 'Set-Switch').Replace('[DateTime]::UtcNow', '[Sim]::Read()')",
        ". ([scriptblock]::Create($fn))",
        "$SwitchPath = 'unused'; $script:blockSec = 0; $SwitchRetrySeconds = 1.0",
        "function New-SwitchText { return 'x' }",
        "function Write-AtomicText([string]$Path, [string]$Text) { $script:writes++; [Sim]::Work(20000); if ($script:writes -le $script:refuse) { throw 'held' } }",
        "function Start-Sleep([int]$Milliseconds) { [Sim]::Nap($Milliseconds) }",
        "foreach ($list in ([CostList]::new()), ([FullList]::new())) { foreach ($n in 0, 1) {",
        "    [Sim]::True = 0; $script:writes = 0; $script:refuse = $n; $script:switchAttempts = $list",
        "    $from = [Sim]::Read()",
        "    try { Set-Switch 'REVERTED' 1 -1; $r = 'returned' } catch { $r = 'threw ' + $_.Exception.Message }",
        "    Write-Output ('{0}|{1}|{2}' -f $r, $script:writes, ($n -eq 0 -and ($script:switchWrittenAt - $from).TotalMilliseconds -lt 3))",
        "} }",
    ]))
    assert out.returncode == 0, out.stdout + out.stderr
    assert out.stdout.strip().splitlines() == ["returned|1|True", "returned|2|False"] * 2, out.stdout + out.stderr


@pytest.mark.parametrize("target, reason", [
    (r"\\localhost\no-such-share\attempts.jsonl", "attempts-file-not-local"),    # A2: a stalled share would hold the driver's exit
    (r"other\ab-stop", "attempts-file-reserved-name"),                           # A3: it would stop another window
    (r"other\AB-SAMPLES.JSONL", "attempts-file-reserved-name"),
    (r"other\ab-stop::$DATA", "attempts-file-reserved-name"),
    (r"other\earlier.jsonl", "attempts-file-exists"),                            # A3: another run's file
    (r"other\ab-verdict.json", "attempts-file-reserved-name"),                   # r18 A4: the evaluator's outputs
    (r"other\AB-HOLDS.JSONL", "attempts-file-reserved-name"),
    (r"other\ab-headroom-summary.json", "attempts-file-reserved-name"),
    (r"link\attempts.jsonl", "attempts-file-through-link"),                      # r18 A3: a link may name a share
    ("   ", "attempts-file-unusable"),                                           # r18 A5: no path at all
    (r"run-b", "attempts-file-not-jsonl"),                                       # r18 A3: another run's window directory, not there yet
])
def test_the_attempts_file_is_a_new_local_file_with_a_name_of_its_own(tmp_path, me, target, reason):
    w = World(tmp_path, "ownfile", me)
    try:
        other = w.root / "other"
        other.mkdir()
        earlier = other / "earlier.jsonl"
        earlier.write_bytes(b"{}\n")
        path = target if target.startswith("\\\\") or not target.strip() else str(w.root / target)
        if target.startswith("link"):
            made = _ps(["-Command", f"$null = New-Item -ItemType Junction -Path '{w.root / 'link'}' -Target '{other}'"])
            assert made.returncode == 0, made.stdout + made.stderr
        out = subprocess.run(w.args(0.001, 0.01, ["-SwitchAttemptsFile", path]), capture_output=True, text=True, timeout=120)
        assert out.returncode == 2 and f"AB_REFUSED reason={reason}" in out.stdout, (out.returncode, out.stdout, out.stderr)
        assert sorted(p.name for p in other.iterdir()) == ["earlier.jsonl"] and earlier.read_bytes() == b"{}\n", "a refused run wrote something"
    finally:
        w.close()


def test_a_write_of_a_new_file_never_appends_to_one_that_is_there(tmp_path):
    # adversary r17 A3: two runs given one name, or a file made after the preflight looked
    target, fresh = tmp_path / "taken.jsonl", tmp_path / "fresh.jsonl"
    target.write_bytes(b"first\n")
    got = _module_call(tmp_path, "\n".join([
        f"$said = foreach ($p in '{target}', '{fresh}') {{",
        "    try { Write-HeavySlotAbFile -Path $p -Text 'second' -Append -New; 'wrote' } catch { 'refused' } }",
        "Write-Output ($said -join '|')",
    ]))
    assert got == "refused|wrote" and target.read_bytes() == b"first\n" and fresh.read_bytes() == b"second", (got, target.read_bytes())


def test_r4b_A1_a_blocks_start_is_the_attempt_that_landed_not_the_start_of_a_retry_loop(tmp_path, me):
    w = World(tmp_path, "retrystart", me)
    holder = None
    try:
        # 36 s window, 4.2 s blocks; the retry budget must outlast the hold below on any host, so it is not the 10 s default
        attempts_file = w.root / "attempts.jsonl"
        proc = w.start(0.01, 0.07, ["-SwitchRetrySeconds", "60", "-SwitchAttemptsFile", str(attempts_file)])
        assert _wait(lambda: (w.switch_doc() or {}).get("state") == "A", 60), w.text()
        holder = open(w.switch, "rb")  # the next block's rewrite cannot replace the file while this is open
        opened = datetime.now(UTC)
        held = json.loads(holder.read())
        # Held until 10 s past the next edge, by the test's own clock: the attempts are written only after the retry loop, so there is
        # nothing to wait on. Only a poll stalling for about 10 s past that edge could leave the hold untried.
        next_edge = _parse_iso(held["windowStartUtc"]) + timedelta(seconds=4.2 * (held["block"] + 1))
        _sleep_until(max(next_edge, opened) + timedelta(seconds=10))
        closed = datetime.now(UTC)
        holder.close()
        holder = None
        assert proc.wait(timeout=120) == 0, w.text()
        attempts = _switch_attempts(attempts_file, w.receipt()["driverPid"])
        refusals = _refusals(attempts)
        during = [t for t in refusals if _in_order(opened, t) and _in_order(t, closed)]
        assert len(during) >= 3, ("no retry loop was really running during the hold", opened, closed, refusals)
        row = next(r for r in w.blocks() if r["block"] > held["block"])
        _assert_landed_after_refusals(row, attempts)
        _assert_row_is_the_landed_attempt(row, attempts, closed)
        _assert_every_landed_block_has_its_row(w.blocks(), attempts)
    finally:
        if holder:
            holder.close()
        w.close()


@pytest.mark.parametrize("what", ["ledger", "receipts"])
def test_r4b_A2_a_source_that_existed_at_the_baseline_and_is_gone_ends_the_window_aborted(tmp_path, me, what):
    w = World(tmp_path, "gone-" + what, me)
    try:
        proc = w.start(0.01, 0.2)
        assert _wait(lambda: w.blocks(), 60), w.text()
        if what == "ledger":
            os.rename(w.hs / "ledger.jsonl", w.hs / "ledger.gone")
        else:
            os.rename(w.hs / "receipts", w.hs / "receipts.gone")
        code = proc.wait(timeout=90)
        want = "ledger-unreadable" if what == "ledger" else "receipt-unreadable"
        assert code == 3, (code, w.text())
        assert w.receipt()["state"] == "ABORTED" and w.receipt()["reason"].startswith(want), w.receipt()
    finally:
        w.close()


@pytest.mark.parametrize("which,needle", [("ledger", "ledger.jsonl is missing"), ("receipts", "receipts directory is missing")])
def test_r4b_A2_the_evaluator_is_inconclusive_when_the_ledger_or_the_receipts_dir_is_missing(tmp_path, which, needle):
    win, hs = build_window(tmp_path, "missing-" + which)
    if which == "ledger":
        (hs / "ledger.jsonl").unlink()
    else:
        shutil.rmtree(hs / "receipts")
    v, _ = evaluate(tmp_path, "missing-" + which, win, hs)
    assert v["verdict"] == "INCONCLUSIVE" and needle in v["reason"], v


@pytest.mark.parametrize("tail,want", [
    ('{"at":"%s","event":"unguarded","ticket":"u9","label":"mlv:X:build","reason":"t"}', "unguarded"),
    ('{"at": "2026-11', "ledger-unreadable"),
])
def test_r4b_A3_an_unterminated_last_ledger_record_is_read_in_the_final_sweep_never_held_back_for_ever(tmp_path, me, tail, want):
    w = World(tmp_path, "tail-" + want, me)
    try:
        proc = w.start(0.004, 0.2, poll=5)     # polls at ~0, 5, 10 s; the window ends at 14.4 s
        assert _wait(lambda: w.blocks(), 60), w.text()
        end = _parse_iso(w.blocks()[0]["windowEndUtc"])
        assert _wait(lambda: datetime.now(UTC) >= end - timedelta(seconds=1.6), 60)
        text = (tail % iso(datetime.now(UTC))) if "%s" in tail else tail
        with open(w.hs / "ledger.jsonl", "ab") as fh:
            fh.write(text.encode("ascii"))      # no trailing newline
        assert proc.wait(timeout=60) == 3, w.text()
        assert w.receipt()["state"] == "ABORTED" and w.receipt()["reason"].startswith(want), w.receipt()
        assert w.switch_doc()["state"] == "REVERTED"
    finally:
        w.close()


def test_r4b_A4_the_switch_temp_file_name_may_not_be_a_read_only_input(tmp_path, me):
    w = World(tmp_path, "tmpalias", me)
    try:
        w.feed.close()
        tmp_feed = Path(str(w.switch) + ".tmp")
        _write_feed_rows(tmp_feed, [datetime.now()])
        before = tmp_feed.read_bytes()
        w.switch.write_text(json.dumps(switch_doc(me)), encoding="ascii")    # an existing switch: the first write is the revert, through <switch>.tmp
        args = w.args(0.004, 0.05)
        args[args.index("-CoreTempFeed") + 1] = str(tmp_feed)
        out = subprocess.run(args, capture_output=True, text=True, timeout=120)
        assert out.returncode == 2 and "AB_REFUSED reason=path-overlap" in out.stdout, (out.returncode, out.stdout, out.stderr)
        assert tmp_feed.read_bytes() == before, "the feed was overwritten through the switch's temp name"
    finally:
        w.close()


def test_r4b_A4_an_evaluator_output_that_is_a_symlink_onto_an_input_is_refused(tmp_path):
    win, hs = build_window(tmp_path, "outalias")
    try:
        os.symlink(hs / "ledger.jsonl", win / "ab-holds.jsonl")
    except OSError:
        pytest.skip("no symlink rights on this host")
    before = (hs / "ledger.jsonl").read_bytes()
    out = _ps(["-File", str(EVALUATOR), "-WindowDir", str(win), "-HeavySlotDir", str(hs), "-SkipHeadroom", "-EventProbeFile", str(tmp_path / "outalias" / "event.txt")])
    assert out.returncode == 2 and "AB_EVAL_REFUSED output-alias" in out.stdout, (out.returncode, out.stdout, out.stderr)
    assert (hs / "ledger.jsonl").read_bytes() == before, "the evaluator truncated the ledger through the alias"


@pytest.mark.parametrize("kind", ["receipt-empty-class", "receipt-missing-class", "held-empty-class"])
def test_r4b_A5_a_receipt_or_held_record_with_no_class_is_not_shared(tmp_path, me, kind):
    w = World(tmp_path, kind, me)
    try:
        proc = w.start(0.01, 0.2)
        assert _wait(lambda: w.blocks(), 60), w.text()
        if kind.startswith("receipt"):
            rec = {"ticket": "x9", "wholeMachine": False}
            if kind == "receipt-empty-class":
                rec["class"] = ""
            (w.hs / "receipts" / (datetime.now(UTC).strftime("%Y%m%dT%H%M%S") + "888Z-1-abcdef.json")).write_text(json.dumps(rec), encoding="ascii")
        else:
            w.add_holder("h9", 0, cls="")
        code = proc.wait(timeout=90)
        assert code == 3, (code, w.text())
        assert w.receipt()["state"] == "ABORTED" and w.receipt()["reason"].startswith("exclusive-admit"), w.receipt()
    finally:
        w.close()


def test_r4b_A6_a_nan_commit_reading_is_unknown_not_above_the_floor(tmp_path, me):
    w = World(tmp_path, "nancommit", me)
    try:
        w.memory.write_text(json.dumps({"freeCommitGB": "NaN", "freePhysGB": "NaN"}), encoding="ascii")
        out = subprocess.run(w.args(0.004, 0.05), capture_output=True, text=True, timeout=120)
        assert out.returncode == 2 and "AB_REFUSED reason=low-commit" in out.stdout, (out.returncode, out.stdout, out.stderr)
    finally:
        w.close()


def test_r4b_A6_a_nan_disk_reading_is_unknown_not_above_the_floor(tmp_path, me):
    w = World(tmp_path, "nandisk", me)
    try:
        w.disk.write_text(json.dumps({"freeGiB": "NaN"}), encoding="ascii")
        out = subprocess.run(w.args(0.004, 0.05), capture_output=True, text=True, timeout=120)
        assert out.returncode == 2 and "AB_REFUSED reason=low-disk" in out.stdout, (out.returncode, out.stdout, out.stderr)
    finally:
        w.close()


def test_r4b_A6_a_feed_whose_only_temperature_is_nan_is_unreadable_never_cool(tmp_path, me):
    w = World(tmp_path, "nantemp", me)
    try:
        w.feed.close()
        now = datetime.now()
        w.feed_path.write_text(FEED_HEADER + now.strftime("%d.%m.%Y,%H:%M:%S.") + f"{now.microsecond // 1000:03d}" + ",20.0,NaN,40.0,No,No\n", encoding="ascii")
        out = subprocess.run(w.args(0.004, 0.05), capture_output=True, text=True, timeout=120)
        assert out.returncode == 2 and "AB_REFUSED reason=feed-unreadable" in out.stdout, (out.returncode, out.stdout, out.stderr)
    finally:
        w.close()


def test_r4b_A6_an_infinite_free_commit_in_b_samples_is_unknown_not_a_pass(tmp_path):
    win, hs = build_window(tmp_path, "infcommit")
    rows = [json.loads(line) for line in (win / "ab-samples.jsonl").read_text(encoding="utf-8").splitlines()]
    for r in rows:
        if r["state"] == "B":
            r["free_commit_gb"] = "1e999"
    (win / "ab-samples.jsonl").write_text("\n".join(json.dumps(r) for r in rows) + "\n", encoding="ascii")
    v, _ = evaluate(tmp_path, "infcommit", win, hs)
    # r6 (b): a string where a number belongs is a wrong-typed field, so the row is unknown evidence (named by its field)
    assert v["verdict"] == "INCONCLUSIVE" and ("free commit" in v["reason"] or "free_commit_gb" in v["reason"]), v


def test_r4b_A7_a_feed_clock_that_runs_backwards_ends_the_window_closed(tmp_path, me):
    w = World(tmp_path, "clockback", me)
    try:
        proc = w.start(0.01, 0.2)
        assert _wait(lambda: len(w.samples()) >= 3, 60), w.text()
        w.feed.paused = True
        time.sleep(0.5)
        with open(w.feed_path, "a", encoding="ascii") as fh:     # a row 25 s ahead (inside the 30 s skew), then correctly dated rows resume below it
            fut = datetime.now() + timedelta(seconds=25)
            fh.write(fut.strftime("%d.%m.%Y,%H:%M:%S.") + f"{fut.microsecond // 1000:03d}" + ",20.0,60.0,40.0,No,No\n")
        time.sleep(1.0)      # at least two polls read the future row first
        w.feed.paused = False
        code = proc.wait(timeout=90)
        assert code == 3, (code, w.text())
        assert w.receipt()["state"] == "ABORTED" and w.receipt()["reason"].startswith("feed-time-regressed"), w.receipt()
    finally:
        w.close()


# ---------------------------------------------------------------------------------------------------------------------------
# round r5 (head 4cb29776): adversary pass 5 (nine introduced majors), each fed its own input. Every test fails on 4cb29776 except the
# one marked GUARD, which pins a fix the A4 change needed (it passes there only because that code skipped the damaged line).
# ---------------------------------------------------------------------------------------------------------------------------
def test_r5_A1_a_cool_future_row_followed_by_a_hot_older_row_is_a_feed_regression(tmp_path, me):
    w = World(tmp_path, "interleave", me)
    try:
        proc = w.start(0.01, 0.2)
        assert _wait(lambda: len(w.samples()) >= 3, 60), w.text()
        w.feed.paused = True
        time.sleep(0.5)
        with open(w.feed_path, "a", encoding="ascii") as fh:
            fut = datetime.now() + timedelta(seconds=25)
            hot = datetime.now()
            fh.write(fut.strftime("%d.%m.%Y,%H:%M:%S.") + f"{fut.microsecond // 1000:03d}" + ",20.0,60.0,40.0,No,No\n")     # valid and cool, t+25
            fh.write(hot.strftime("%d.%m.%Y,%H:%M:%S.") + f"{hot.microsecond // 1000:03d}" + ",20.0,96.0,40.0,No,No\n")     # valid and hot, t
        time.sleep(1.0)
        w.feed.paused = False
        code = proc.wait(timeout=90)
        assert code == 3, (code, w.text())
        assert w.receipt()["state"] == "ABORTED" and w.receipt()["reason"].startswith("feed-time-regressed"), w.receipt()
    finally:
        w.close()


def test_r5_A2_a_planted_receipt_temp_name_is_a_leftover_never_a_write_target(tmp_path, me):
    w = World(tmp_path, "tmplink", me)
    try:
        w.window.mkdir()
        try:
            os.symlink(w.feed_path, w.window / "ab-receipt.json.tmp")
        except OSError:
            pytest.skip("no symlink rights on this host")
        out = subprocess.run(w.args(0.004, 0.05), capture_output=True, text=True, timeout=120)
        assert out.returncode == 2 and "AB_REFUSED reason=window-dir-used" in out.stdout, (out.returncode, out.stdout, out.stderr)
        assert FEED_HEADER in w.feed_path.read_text(encoding="ascii") and "heavy-slot-ab-receipt" not in w.feed_path.read_text(encoding="ascii")
    finally:
        w.close()


@pytest.mark.parametrize("what,reason", [("ledger", "ledger-missing"), ("receipts", "receipts-dir-missing")])
def test_r5_A3_a_heavy_slot_with_no_ledger_or_no_receipts_dir_is_refused_not_read_as_no_events(tmp_path, me, what, reason):
    w = World(tmp_path, "absent-" + what, me)
    try:
        if what == "ledger":
            (w.hs / "ledger.jsonl").unlink()
        else:
            shutil.rmtree(w.hs / "receipts")
        out = subprocess.run(w.args(0.004, 0.05), capture_output=True, text=True, timeout=120)
        assert out.returncode == 2 and f"AB_REFUSED reason={reason}" in out.stdout, (out.returncode, out.stdout, out.stderr)
        assert not w.window.exists() and not w.switch.exists()
    finally:
        w.close()


def test_r5_A4_a_complete_ledger_line_that_does_not_parse_ends_the_window_aborted(tmp_path, me):
    w = World(tmp_path, "garbageline", me)
    try:
        proc = w.start(0.01, 0.2)
        assert _wait(lambda: w.blocks(), 60), w.text()
        with open(w.hs / "ledger.jsonl", "ab") as fh:
            fh.write(b'{"at": "2026-11\n')
        code = proc.wait(timeout=90)
        assert code == 3, (code, w.text())
        assert w.receipt()["state"] == "ABORTED" and w.receipt()["reason"].startswith("ledger-unreadable"), w.receipt()
    finally:
        w.close()


def test_r5_A4_GUARD_a_record_still_being_written_at_the_baseline_is_not_a_garbage_line(tmp_path, me):
    w = World(tmp_path, "midwrite", me)
    try:
        (w.hs / "ledger.jsonl").write_bytes(b'{"at":"2020-01-01T00:00:00.000Z","event":"admit","ticket":"old"')      # no newline yet
        proc = w.start(0.01, 0.2)
        assert _wait(lambda: w.blocks(), 60), w.text()
        with open(w.hs / "ledger.jsonl", "ab") as fh:
            fh.write(b',"label":"mlv:X:build","class":"shared"}\n')                                                     # the writer finishes it
        assert proc.wait(timeout=90) == 0, w.text()
        assert w.receipt()["state"] == "DONE", w.receipt()
    finally:
        w.close()


def test_r5_A5_a_done_receipt_with_no_window_binding_is_inconclusive(tmp_path):
    win, hs = build_window(tmp_path, "unbound")
    (win / "ab-receipt.json").write_text(json.dumps({"state": "DONE"}), encoding="ascii")
    v, _ = evaluate(tmp_path, "unbound", win, hs)
    assert v["verdict"] == "INCONCLUSIVE" and "windowStartUtc" in v["reason"] and "endedUtc" in v["reason"], v


def test_r5_A6_a_receipt_with_no_ticket_identity_written_in_the_window_is_inconclusive(tmp_path):
    win, hs = build_window(tmp_path, "emptyreceipt")
    (hs / "receipts" / "unknown.json").write_text("{}", encoding="ascii")
    v, _ = evaluate(tmp_path, "emptyreceipt", win, hs)
    assert v["verdict"] == "INCONCLUSIVE" and "cannot be read" in v["reason"], v
    assert v["input_problems"]["receipts_unreadable"] == 1


def test_r5_A7_a_sample_with_no_block_state_is_not_dropped_from_the_b_minimum(tmp_path):
    win, hs = build_window(tmp_path, "nostate")
    rows = [json.loads(line) for line in (win / "ab-samples.jsonl").read_text(encoding="utf-8").splitlines()]
    row = next(r for r in rows if r["utc"] == iso(block_start(1)))
    row["state"] = ""
    row["free_commit_gb"] = 1
    (win / "ab-samples.jsonl").write_text("\n".join(json.dumps(r) for r in rows) + "\n", encoding="ascii")
    v, _ = evaluate(tmp_path, "nostate", win, hs)
    assert v["verdict"] == "INCONCLUSIVE" and "no usable block state" in v["reason"], v


def test_r5_A8_a_retry_that_outlasts_block_edges_lands_the_block_due_now_not_an_obsolete_one(tmp_path, me):
    w = World(tmp_path, "staleblock", me)
    holder = None
    try:
        attempts_file = w.root / "attempts.jsonl"
        proc = w.start(0.006, 0.01, ["-SwitchRetrySeconds", "60", "-SwitchAttemptsFile", str(attempts_file)])    # 21.6 s window, 0.6 s blocks
        assert _wait(lambda: (w.switch_doc() or {}).get("state") == "A", 60), w.text()
        holder = open(w.switch, "rb")    # not delete-shared: every rewrite fails until this is closed, across several block edges
        held = json.loads(holder.read())
        far = _parse_iso(held["windowStartUtc"]) + timedelta(seconds=0.6 * (held["block"] + 3))    # an attempt must be refused at least three blocks on
        # Held past `far` and at least 12 s, by the test's own clock: the attempts are written only after the retry loop. The driver
        # rewrites at the next 0.6 s edge, so only a poll stalling for about 11 s could leave the hold untried.
        _sleep_until(max(far, datetime.now(UTC) + timedelta(seconds=12)))
        holder.close()
        holder = None
        assert proc.wait(timeout=60) == 0, w.text()
        rows = w.blocks()
        assert len(rows) >= 2, rows
        attempts = _switch_attempts(attempts_file, w.receipt()["driverPid"])
        refusals = _refusals(attempts)
        assert any(t >= far for t in refusals), ("no attempt was refused three blocks on", far, refusals)
        # the landing attempt began after `refused` (a clock stepped back within CLOCK_STEP aside), so it owes at least the block due then
        row = next(r for r in rows if r["block"] > held["block"])
        refused = _assert_landed_after_refusals(row, attempts)
        owed = _block_at(refused - CLOCK_STEP, _parse_iso(row["windowStartUtc"]), 0.6)
        assert row["block"] >= owed, f"block {row['block']} was applied after block {owed} was due: {row}"
        _assert_landed_blocks(rows, attempts, 0.6)
        _assert_blocks_fit_their_stamps(rows, 0.6, attempts)
    finally:
        if holder:
            holder.close()
        w.close()


def test_r5_A9_an_output_that_is_a_hard_link_onto_an_input_never_truncates_it(tmp_path):
    win, hs = build_window(tmp_path, "hardlink")
    os.link(hs / "ledger.jsonl", win / "ab-holds.jsonl")
    before = (hs / "ledger.jsonl").read_bytes()
    _ps(["-File", str(EVALUATOR), "-WindowDir", str(win), "-HeavySlotDir", str(hs), "-SkipHeadroom", "-EventProbeFile", str(tmp_path / "hardlink" / "event.txt"),
         "-Now", iso(block_start(N_BLOCKS) + timedelta(hours=2))])
    assert (hs / "ledger.jsonl").read_bytes() == before, "the evaluator wrote through a hard link into the HeavySlot ledger"


# ---------------------------------------------------------------------------------------------------------------------------
# round r6 (head b3df3428): adversary pass 6 (A1-A7) fixed BY CLASS. Each class has ONE helper in HeavySlotAb.psm1 that every site
# calls: (a) write safety, (b) row parse (unknown evidence fails closed), (c) ordering (watermark, retry start). One test per class at
# each pass-6 site and one per sibling where a seam allows. Every test below fails on b3df3428's tool files except the 8.3 test and the
# static sweep pin, which are containment / sweep guards.
# ---------------------------------------------------------------------------------------------------------------------------
def _feed_line(when: datetime, temp=60.0) -> str:
    return when.strftime("%d.%m.%Y,%H:%M:%S.") + f"{when.microsecond // 1000:03d}" + f",20.0,{temp},40.0,No,No\n"


def _static_feed(w: World):
    w.feed.close()
    w.feed_path.write_text(FEED_HEADER + _feed_line(datetime.now()), encoding="ascii")
    return w.feed_path.read_bytes()


def test_r6_a_A1_a_planted_switch_tmp_hard_link_onto_the_feed_is_never_truncated(tmp_path, me):
    w = World(tmp_path, "r6tmplink", me)
    try:
        before = _static_feed(w)
        w.switch.write_text("{}", encoding="ascii")                  # an existing switch: the preflight revert is the first write
        os.link(w.feed_path, Path(str(w.switch) + ".tmp"))
        subprocess.run(w.args(0.002, 0.05), capture_output=True, text=True, timeout=120)
        assert w.feed_path.read_bytes() == before, "the feed was truncated through the hard-linked <switch>.tmp"
    finally:
        w.close()


def test_r6_a_A1_sibling_a_receipt_tmp_hard_link_planted_during_the_window_is_never_written_through(tmp_path, me):
    w = World(tmp_path, "r6rcpttmp", me)
    try:
        proc = w.start(0.003, 0.2)
        assert _wait(lambda: w.blocks(), 60), w.text()
        os.link(w.feed_path, w.window / "ab-receipt.json.tmp")     # after the preflight check of leftover names
        proc.wait(timeout=90)
        text = w.feed_path.read_text(encoding="ascii", errors="replace")
        assert text.startswith(FEED_HEADER) and "heavy-slot-ab-receipt" not in text, "the receipt write went through the planted temp name"
    finally:
        w.close()


def test_r6_a_A1_sibling_a_samples_file_swapped_for_a_hard_link_is_refused_not_appended_through(tmp_path, me):
    w = World(tmp_path, "r6samplelink", me)
    try:
        proc = w.start(0.01, 0.2)
        assert _wait(lambda: len(w.samples()) >= 2, 60), w.text()
        samples = w.window / "ab-samples.jsonl"

        def swap():
            try:
                samples.unlink()
                os.link(w.feed_path, samples)
                return True
            except OSError:
                return False
        assert _wait(swap, 20, 0.01), "could not swap the samples file"
        code = proc.wait(timeout=90)
        assert '"free_commit_gb"' not in w.feed_path.read_text(encoding="ascii", errors="replace"), "a sample was appended into the feed"
        assert code == 3 and "write-alias" in w.receipt()["reason"], (code, w.receipt(), w.text())
    finally:
        w.close()


def test_r6_a_A1_sibling_a_switch_lock_that_is_a_hard_link_onto_the_feed_is_refused(tmp_path, me):
    w = World(tmp_path, "r6locklink", me)
    try:
        _static_feed(w)
        os.link(w.feed_path, Path(str(w.switch) + ".lock"))
        out = subprocess.run(w.args(0.002, 0.05), capture_output=True, text=True, timeout=120)
        assert out.returncode == 2 and "write-alias" in out.stdout, (out.returncode, out.stdout, out.stderr)
    finally:
        w.close()


def test_r6_a_A1_sibling_an_evaluator_output_that_is_a_hard_link_is_refused_up_front(tmp_path):
    win, hs = build_window(tmp_path, "r6verdictlink")
    os.link(hs / "ledger.jsonl", win / "ab-verdict.json")
    out = _ps(["-File", str(EVALUATOR), "-WindowDir", str(win), "-HeavySlotDir", str(hs), "-SkipHeadroom", "-EventProbeFile", str(tmp_path / "r6verdictlink" / "event.txt"),
               "-Now", iso(block_start(N_BLOCKS) + timedelta(hours=2))])
    assert out.returncode == 2 and "AB_EVAL_REFUSED output-alias" in out.stdout, (out.returncode, out.stdout, out.stderr)


def test_r6_a_sweep_every_write_in_the_driver_and_evaluator_goes_through_the_shared_writer():
    for path in (DRIVER, EVALUATOR):
        text = path.read_text(encoding="ascii")
        for raw in ("WriteAllText", "AppendAllText", "FileMode]::Create", "FileMode]::OpenOrCreate", "FileMode]::Append", "Set-Content", "Out-File", "Add-Content"):
            assert raw not in text, f"{path.name} writes with {raw} instead of Write-HeavySlotAbFile / Open-HeavySlotAbLockFile"


def test_r6_b_A3_a_b_sample_with_null_holders_and_low_commit_is_unknown_not_skipped(tmp_path):
    win, hs = build_window(tmp_path, "r6nullholders")
    rows = [json.loads(line) for line in (win / "ab-samples.jsonl").read_text(encoding="utf-8").splitlines()]
    row = next(r for r in rows if r["utc"] == iso(T0 + timedelta(minutes=30)))
    row["holders"] = None
    row["free_commit_gb"] = 1
    (win / "ab-samples.jsonl").write_text("\n".join(json.dumps(r) for r in rows) + "\n", encoding="ascii")
    v, _ = evaluate(tmp_path, "r6nullholders", win, hs)
    assert v["verdict"] == "INCONCLUSIVE" and "unknown evidence" in v["reason"] and "holders" in v["reason"], v


def test_r6_b_A4_a_receipt_with_an_unparseable_finished_at_is_unknown_not_dropped(tmp_path):
    win, hs = build_window(tmp_path, "r6badfinish")
    path = hs / "receipts" / "t054.json"
    rec = json.loads(path.read_text(encoding="ascii"))
    rec["finishedAt"] = "bad"
    path.write_text(json.dumps(rec), encoding="ascii")
    v, _ = evaluate(tmp_path, "r6badfinish", win, hs)
    assert v["verdict"] == "INCONCLUSIVE" and "cannot be read" in v["reason"] and "t054.json" in v["reason"], v
    assert v["input_problems"]["receipts_unreadable"] == 1


def test_r6_b_A5_a_complete_ledger_record_with_a_null_time_ends_the_window(tmp_path, me):
    w = World(tmp_path, "r6nullat", me)
    try:
        proc = w.start(0.01, 0.2)
        assert _wait(lambda: w.blocks(), 60), w.text()
        w.append_ledger({"at": None, "event": "unguarded", "ticket": "u1"})
        code = proc.wait(timeout=90)
        assert code == 3 and w.receipt()["reason"].startswith("ledger-unreadable"), (code, w.receipt(), w.text())
    finally:
        w.close()


def test_r6_b_A5_sibling_an_undated_reaped_row_is_unknown_evidence_in_the_evaluator(tmp_path):
    win, hs = build_window(tmp_path, "r6reapednull")
    with open(hs / "ledger.jsonl", "a", encoding="ascii") as fh:
        fh.write(json.dumps({"at": "bad", "event": "reaped", "kind": "held", "ticket": "t030", "pid": 1}) + "\n")
    v, _ = evaluate(tmp_path, "r6reapednull", win, hs)
    assert v["verdict"] == "INCONCLUSIVE" and "unknown evidence" in v["reason"], v


def test_r6_b_A7_nine_copies_of_one_receipt_are_one_identity_never_nine_tickets(tmp_path):
    win, hs = build_window(tmp_path, "r6copies", b_pytest=[2])
    sole = hs / "receipts" / "t043.json"
    assert json.loads(sole.read_text(encoding="ascii"))["label"].endswith(":pytest")
    for i in range(9):
        shutil.copyfile(sole, hs / "receipts" / f"copy{i}.json")
    v, _ = evaluate(tmp_path, "r6copies", win, hs)
    assert v["verdict"] == "INCONCLUSIVE" and "duplicate ticket t043" in v["reason"], v
    assert v["b_pytest"]["tickets"] == 0, v["b_pytest"]


def test_r6_b_A7_sibling_two_held_records_for_one_ticket_are_never_two_holders(tmp_path, me):
    w = World(tmp_path, "r6heldcopy", me)
    try:
        w.add_holder("d1", 0)
        shutil.copyfile(w.hs / "held" / "d1.json", w.hs / "held" / "d1-copy.json")
        proc = w.start(0.01, 0.2)
        code = proc.wait(timeout=90)
        assert all(s["holders"] < 2 for s in w.samples()), [s["holders"] for s in w.samples()]
        assert code == 3 and w.receipt()["reason"].startswith("held-unreadable"), (code, w.receipt(), w.text())
    finally:
        w.close()


def test_r6_b_sibling_a_receipt_whose_whole_machine_is_not_a_bool_is_unknown_not_shared(tmp_path, me):
    w = World(tmp_path, "r6wholestr", me)
    try:
        proc = w.start(0.01, 0.2)
        assert _wait(lambda: w.blocks(), 60), w.text()
        (w.hs / "receipts" / (datetime.now(UTC).strftime("%Y%m%dT%H%M%S") + "777Z-1-abcdef.json")).write_text(
            json.dumps({"ticket": "x7", "class": "shared", "wholeMachine": "yes"}), encoding="ascii")
        code = proc.wait(timeout=90)
        assert code == 3 and w.receipt()["reason"].startswith("receipt-unreadable"), (code, w.receipt(), w.text())
    finally:
        w.close()


def test_r6_b_sibling_a_complete_feed_row_with_a_bad_date_is_unknown_not_skipped(tmp_path, me):
    w = World(tmp_path, "r6feedbad", me)
    try:
        proc = w.start(0.01, 0.2)
        assert _wait(lambda: len(w.samples()) >= 2, 60), w.text()
        with open(w.feed_path, "a", encoding="ascii") as fh:
            fh.write("99.99.2026,25:61:00.000,20.0,99.0,40.0,No,No\n")
        code = proc.wait(timeout=90)
        assert code == 3 and w.receipt()["reason"].startswith("feed-unreadable"), (code, w.receipt(), w.text())
    finally:
        w.close()


def test_r6_c_A2_hot_rows_below_a_future_watermark_across_reads_are_a_regression(tmp_path, me):
    w = World(tmp_path, "r6watermark", me)
    try:
        proc = w.start(0.004, 0.2)
        assert _wait(lambda: len(w.samples()) >= 2, 60), w.text()
        w.feed.paused = True
        time.sleep(0.3)
        start = datetime.now()
        with open(w.feed_path, "a", encoding="ascii") as fh:
            fh.write(_feed_line(start + timedelta(seconds=25)))           # a cool row 25 s ahead: inside the 30 s skew
        k = 1
        while proc.poll() is None and k < 60:
            time.sleep(0.7)                                                # more than two polls: each pair lands in a later read
            now = datetime.now()
            with open(w.feed_path, "a", encoding="ascii") as fh:
                fh.write(_feed_line(now, 96.0) + _feed_line(now + timedelta(seconds=25)))
            k += 1
        code = proc.wait(timeout=90)
        assert code == 3 and w.receipt()["reason"].startswith("feed-time-regressed"), (code, w.receipt(), w.text())
    finally:
        w.close()


def _module_call(tmp_path: Path, body: str) -> str:
    script = tmp_path / "module-call.ps1"
    script.write_text(f"$ErrorActionPreference = 'Stop'\nImport-Module -Force '{MODULE}'\n{body}\n", encoding="ascii")
    out = _ps(["-File", str(script)])
    assert out.returncode == 0, out.stdout + out.stderr
    return out.stdout.strip()


def test_r6_c_A2_the_watermark_helper_refuses_any_non_monotonic_read(tmp_path):
    got = _module_call(tmp_path, "\n".join([
        "$t = [DateTime]::new(2026, 1, 5, 12, 0, 0, [DateTimeKind]::Utc)",
        "$a = Step-HeavySlotAbWatermark -Times @($t.AddSeconds(25), $t.AddSeconds(1)) -Watermark $null",
        "$b = Step-HeavySlotAbWatermark -Times @($t.AddSeconds(1), $t.AddSeconds(26)) -Watermark $t.AddSeconds(25)",
        "$c = Step-HeavySlotAbWatermark -Times @($t.AddSeconds(20), $t.AddSeconds(26), $t.AddSeconds(27)) -Watermark $t.AddSeconds(25)",
        "$d = Step-HeavySlotAbWatermark -Times @($t.AddSeconds(3)) -Watermark $t.AddSeconds(25)",
        "Write-Output ('{0}|{1}|{2}|{3}|{4}' -f $a.Regressed, $b.Regressed, $c.Regressed, (@($c.NewIndex) -join ','), $d.Regressed)",
    ]))
    assert got == "True|False|False|1,2|True", got


def test_r6_c_A6_a_retry_may_not_start_after_the_budget_minus_its_maximum_jitter(tmp_path):
    got = _module_call(tmp_path, "\n".join([
        "$g = [DateTime]::new(2026, 1, 5, 12, 0, 10, [DateTimeKind]::Utc)",
        "$late = Test-HeavySlotAbRetryMayStart -Now $g.AddMilliseconds(-10) -GiveUp $g -MaxJitterMs 40",      # 9.990 s into a 10 s budget
        "$early = Test-HeavySlotAbRetryMayStart -Now $g.AddMilliseconds(-50) -GiveUp $g -MaxJitterMs 40",
        "Write-Output ('{0}|{1}' -f $late, $early)",
    ]))
    assert got == "False|True", got
    assert "Test-HeavySlotAbRetryMayStart" in DRIVER.read_text(encoding="ascii"), "Set-Switch must ask the shared retry rule"


def test_r6_the_evaluator_refuses_a_window_dir_named_by_its_8dot3_short_name_under_the_heavy_slot_dir(tmp_path):
    import ctypes
    hs = tmp_path / "heavyslot-long-directory-name"
    (hs / "receipts").mkdir(parents=True)
    (hs / "ledger.jsonl").write_text("", encoding="ascii")
    win = hs / "window-long-directory-name"
    win.mkdir()
    buf = ctypes.create_unicode_buffer(1024)
    n = ctypes.windll.kernel32.GetShortPathNameW(str(win), buf, 1024)
    short = buf.value if n else ""
    if not short or short.lower() == str(win).lower() or "~" not in short:
        pytest.skip("8.3 short names are not generated on this volume")
    out = _ps(["-File", str(EVALUATOR), "-WindowDir", short, "-HeavySlotDir", str(hs), "-SkipHeadroom"])
    assert out.returncode == 2 and "path-overlap" in out.stdout, (short, out.returncode, out.stdout, out.stderr)


# ---------------------------------------------------------------------------------------------------------------------------
# round r10 (head 41d12861): Sol r8 B1-B5, each fed its own input. Every test below fails on 41d12861's tool files.
# The driver-internal ones (B3 retry deadline, B4 finalizer, B5 ledger offset) run the driver's OWN code, cut out of the script by the
# PowerShell parser, with only its I/O seams stubbed: they never carry a copy of the code they test.
# ---------------------------------------------------------------------------------------------------------------------------
_AST_PREAMBLE = "\n".join([
    "$ErrorActionPreference = 'Stop'",
    "$ast = [System.Management.Automation.Language.Parser]::ParseFile('{driver}', [ref]$null, [ref]$null)",
    "function Get-DriverFunction([string]$Name) {{",
    "    $hit = $ast.Find({{ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq $Name }}.GetNewClosure(), $true)",
    "    if ($null -eq $hit) {{ throw \"no function $Name in the driver\" }}",
    "    return $hit.Extent.Text",
    "}}",
])


def _driver_cut(tmp_path: Path, body: str, module=True):
    script = tmp_path / "driver-cut.ps1"
    pre = _AST_PREAMBLE.format(driver=DRIVER)
    if module:
        pre += f"\nImport-Module -Force '{MODULE}'"
    script.write_text(pre + "\n" + body + "\n", encoding="ascii")
    return _ps(["-File", str(script)])


def test_r10_B1_B2_B4_the_shared_helpers_hold_their_rules(tmp_path):
    got = _module_call(tmp_path, "\n".join([
        "$t = [DateTime]::new(2026, 1, 5, 12, 0, 0, [DateTimeKind]::Utc)",
        # B1: no previous poll -> no observed interval -> no credit; inside the interval -> min of the bracketing polls; far before it -> 0
        "$h = @(",
        "  (Get-HeavySlotAbRowHolders -PrevPollUtc $null -PrevHolders $null -Holders 2 -RowUtc $t -LeadSeconds 15),",
        "  (Get-HeavySlotAbRowHolders -PrevPollUtc $t -PrevHolders 2 -Holders 2 -RowUtc $t.AddSeconds(5) -LeadSeconds 15),",
        "  (Get-HeavySlotAbRowHolders -PrevPollUtc $t -PrevHolders 2 -Holders 2 -RowUtc $t.AddSeconds(-600) -LeadSeconds 15),",
        "  (Get-HeavySlotAbRowHolders -PrevPollUtc $t -PrevHolders 1 -Holders 2 -RowUtc $t.AddSeconds(5) -LeadSeconds 15))",
        # B2: the retained tail of the same stream passes; a never-delivered (hot) row below the watermark is a regression
        "$seen = New-Object 'System.Collections.Generic.HashSet[string]'",
        "$r1 = @([pscustomobject]@{ utc = $t; temp = 60.0 }, [pscustomobject]@{ utc = $t.AddSeconds(2); temp = 61.0 })",
        "$s1 = Step-HeavySlotAbWatermark -Times @($r1 | ForEach-Object { $_.utc }) -Watermark $null -Keys @($r1 | ForEach-Object { Get-HeavySlotAbFeedRowKey $_ }) -Seen $seen",
        "$r2 = @($r1[1], [pscustomobject]@{ utc = $t.AddSeconds(4); temp = 62.0 })",
        "$s2 = Step-HeavySlotAbWatermark -Times @($r2 | ForEach-Object { $_.utc }) -Watermark $s1.Watermark -Keys @($r2 | ForEach-Object { Get-HeavySlotAbFeedRowKey $_ }) -Seen $seen",
        "$r3 = @([pscustomobject]@{ utc = $t.AddSeconds(-6); temp = 96.0 }, [pscustomobject]@{ utc = $t.AddSeconds(5); temp = 60.0 })",
        "$s3 = Step-HeavySlotAbWatermark -Times @($r3 | ForEach-Object { $_.utc }) -Watermark $s2.Watermark -Keys @($r3 | ForEach-Object { Get-HeavySlotAbFeedRowKey $_ }) -Seen $seen",
        # B4: a receipt is owed by an outcome plus a touch of the switch, whatever the directory says
        "$o = @((Test-HeavySlotAbReceiptOwed -Final @{ state = 'DONE' } -SwitchTouched $true), (Test-HeavySlotAbReceiptOwed -Final $null -SwitchTouched $true), (Test-HeavySlotAbReceiptOwed -Final @{ state = 'DONE' } -SwitchTouched $false))",
        "Write-Output ('{0}|{1}/{2}/{3}|{4}|{5}' -f ($h -join ','), $s1.Regressed, $s2.Regressed, $s3.Regressed, (@($s2.NewIndex) -join ','), ($o -join ','))",
    ]))
    assert got == "0,2,0,1|False/False/True|1|True,False,False", got


def test_r10_B1_a_hot_feed_tail_from_before_the_first_poll_is_never_two_holder_heat(tmp_path, me):
    # Sol r8 B1: two holders first seen at the first poll, 451 rows at 91 C dated N-900 s .. N. No poll observed any of those rows, so
    # none of them is overlap; on 41d12861 every one was credited 2 holders and the window aborted warm-while-2 at its first poll.
    w = World(tmp_path, "r10pretail", me)
    try:
        w.add_holder("h0", 0)
        w.add_holder("h1", 1)
        w.feed.paused = True
        time.sleep(0.4)
        now = datetime.now()
        w.feed_path.write_text(FEED_HEADER + "".join(_feed_line(now - timedelta(seconds=900 - 2 * i), 91.0) for i in range(451)), encoding="ascii")
        w.feed.paused = False
        out = subprocess.run(w.args(0.003, 0.05), capture_output=True, text=True, timeout=120)
        rc = w.receipt()
        assert "warm-while-2" not in out.stdout, (out.returncode, rc, out.stdout, out.stderr)
        assert out.returncode == 0 and rc and rc["state"] == "DONE", (out.returncode, rc, out.stdout, out.stderr)
    finally:
        w.close()


def test_r10_B2_a_replaced_feed_hiding_a_new_hot_row_below_the_watermark_fails_closed(tmp_path, me):
    # Sol r8 B2: after the watermark T is accepted the feed is REPLACED by [96 C at T-10, 60 C at T+1]. On 41d12861 the hot row was
    # dropped as "not newer" and the window ran on to a clean DONE; it must end feed-time-regressed.
    w = World(tmp_path, "r10replaced", me)
    try:
        proc = w.start(0.01, 0.2)
        assert _wait(lambda: len(w.samples()) >= 3, 60), w.text()
        w.feed.paused = True
        time.sleep(1.0)                                   # more than two polls accept the last live row: it is the watermark
        now = datetime.now()
        new = w.root / "feed.replacement"
        new.write_text(FEED_HEADER + _feed_line(now - timedelta(seconds=10), 96.0) + _feed_line(now + timedelta(seconds=1)), encoding="ascii")

        def swap():
            try:
                os.replace(new, w.feed_path)              # atomic: the driver never reads a half-written replacement
                return True
            except OSError:
                return False
        assert _wait(swap, 20, 0.02), "could not replace the feed"
        code = proc.wait(timeout=90)
        assert code == 3 and w.receipt()["reason"].startswith("feed-time-regressed"), (code, w.receipt(), w.text())
    finally:
        w.close()


def test_r10_B3_no_retry_starts_after_the_shared_deadline_even_when_the_sleep_overruns(tmp_path):
    # Sol r8 B3: the retry rule was asked BEFORE the jittered sleep only. A sleep that overruns (500 ms here, past a 250 ms budget) must
    # not be followed by an attempt: Set-Switch throws the last error. On 41d12861 the late attempt ran and "returned".
    out = _driver_cut(tmp_path, "\n".join([
        ". ([scriptblock]::Create((Get-DriverFunction 'Set-Switch')))",
        "$SwitchRetrySeconds = 0.25; $SwitchPath = 'unused'; $script:blockSec = 0; $script:writes = 0",
        "function Write-AtomicText([string]$Path, [string]$Text) { $script:writes++; if ($script:writes -eq 1) { throw 'a reader holds the switch' } }",
        "function New-SwitchText { return 'x' }",
        "function Start-Sleep([int]$Milliseconds) { [System.Threading.Thread]::Sleep(500) }",
        "try { Set-Switch 'REVERTED' 1 -1; $r = 'returned' } catch { $r = 'threw' }",
        "Write-Output ('{0}|{1}' -f $r, $script:writes)",
    ]))
    assert out.returncode == 0, out.stdout + out.stderr
    assert out.stdout.strip() == "threw|1", out.stdout + out.stderr


def test_r10_B4_a_vanished_window_dir_is_a_failed_receipt_never_a_done(tmp_path):
    # Sol r8 B4: final DONE, the switch touched and reverted, and the window directory gone at the finalizer. On 41d12861 the receipt
    # branch was skipped by Test-Path and the driver printed AB_DONE and exited 0 with no receipt anywhere.
    gone = tmp_path / "window-gone"
    switch = tmp_path / "switch.json"
    out = _driver_cut(tmp_path, "\n".join([
        ". ([scriptblock]::Create((Get-DriverFunction 'Get-IsoUtc')))",
        ". ([scriptblock]::Create((Get-DriverFunction 'Write-AtomicText')))",
        ". ([scriptblock]::Create((Get-DriverFunction 'Write-SwitchAttempts')))",    # the finalizer's last step; off here
        "$inv = [Globalization.CultureInfo]::InvariantCulture",
        "$try = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.TryStatementAst] -and $null -ne $n.Finally -and $n.Finally.Extent.Text.Contains('revertFailed') }, $true)",
        "$body = $try.Finally.Extent.Text; $body = $body.Substring(1, $body.Length - 2)",
        f"$WindowDir = '{gone}'; $receiptFile = Join-Path $WindowDir 'ab-receipt.json'; $SwitchPath = '{switch}'",
        "function Set-Switch($State, $Count, $Block) { [System.IO.File]::WriteAllText($SwitchPath, (@{ state = $State; count = $Count } | ConvertTo-Json -Compress)) }",
        "function Start-Sleep([int]$Milliseconds) { }",
        "$switchTouched = $true; $blockIndex = 3; $script:refused = $false; $final = @{ state = 'DONE'; reason = 'window-complete' }",
        "$script:windowStart = [DateTime]::UtcNow.AddMinutes(-5); $script:windowEnd = [DateTime]::UtcNow",
        "$Hours = 0.1; $BlockMinutes = 1; $PollSeconds = 1; $nSamples = 10; $mutex = $null; $script:switchLock = $null; $script:windowLock = $null",
        ". ([scriptblock]::Create($body))",
        "exit 0",
    ]))
    assert not gone.exists()
    assert "AB_DONE" not in out.stdout, (out.returncode, out.stdout, out.stderr)
    assert out.returncode == 5 and "AB_RECEIPT_FAILED" in out.stdout, (out.returncode, out.stdout, out.stderr)


def test_r10_B5_a_whitespace_heavy_invalid_field_is_typed_unknown_evidence_never_a_throw(tmp_path):
    got = _module_call(tmp_path, "\n".join([
        "$e = ('{\"at\":\"2026-01-05T12:00:00.000Z\",\"event\":\"admit\",\"class\":\"shared\",\"wholeMachine\":\"' + (' ' * 64) + '\"}') | ConvertFrom-Json",
        "try {",
        "  $p = Read-HeavySlotAbRow -Row $e -Spec ([ordered]@{ at = 'time'; event = 'string'; ticket = 'string?'; class = 'string?'; wholeMachine = 'bool?' })",
        "  Write-Output ('ok={0}|{1}' -f $p.ok, $p.why.StartsWith('wholeMachine is not a valid'))",
        "} catch { Write-Output ('threw: ' + $_.Exception.Message) }",
    ]))
    assert got == "ok=False|True", got


def test_r10_B5_a_ledger_row_with_a_whitespace_heavy_field_ends_the_window_unknown_evidence(tmp_path, me):
    # Sol r8 B5 end to end: on 41d12861 the diagnostic threw after the offset had moved past the row, the next empty read cleared the
    # failure and the window finished DONE over an admit row nobody judged.
    w = World(tmp_path, "r10ledgerws", me)
    try:
        proc = w.start(0.006, 0.2)
        assert _wait(lambda: w.blocks(), 60), w.text()
        w.append_ledger({"at": iso(datetime.now(UTC)), "event": "admit", "ticket": "x9", "class": "shared", "wholeMachine": " " * 64})
        code = proc.wait(timeout=90)
        rc = w.receipt()
        assert code == 3 and rc["reason"].startswith("ledger-unreadable (unknown evidence"), (code, rc, w.text())
    finally:
        w.close()


def test_r10_B5_a_ledger_read_that_throws_while_judging_puts_the_offset_back(tmp_path):
    # Sol r8 B5, the consume-before-judge half: whatever throws while a read's rows are judged, the offset returns to where the read began
    # so the next poll reads the same row again (and a second failure in a row ends the window). On 41d12861 the offset stayed advanced.
    ledger = tmp_path / "ledger.jsonl"
    ledger.write_text(json.dumps({"at": "2026-01-05T12:00:00.000Z", "event": "admit", "ticket": "x9", "class": "shared"}) + "\n", encoding="ascii")
    out = _driver_cut(tmp_path, "\n".join([
        ". ([scriptblock]::Create((Get-DriverFunction 'Get-LedgerFinding')))",
        "function Read-HeavySlotAbRow { throw 'the row parser failed' }",
        "$utf8 = New-Object System.Text.UTF8Encoding($false)",
        f"$script:ledgerPath = '{ledger}'; $script:ledgerOffset = 0; $script:ledgerExisted = $true; $script:finalSweep = $false",
        "$script:windowStart = [DateTime]::new(2026, 1, 1, 0, 0, 0, [DateTimeKind]::Utc)",
        "$f = Get-LedgerFinding",
        "Write-Output ('{0}|{1}|{2}' -f ($null -eq $f), $script:ledgerFailed, $script:ledgerOffset)",
    ]), module=False)
    assert out.returncode == 0, out.stdout + out.stderr
    assert out.stdout.strip() == "True|True|0", out.stdout + out.stderr


def test_r10_B5_sibling_the_evaluator_reads_a_whitespace_heavy_ledger_field_as_unknown_not_an_eval_error(tmp_path):
    win, hs = build_window(tmp_path, "r10evalws")
    with open(hs / "ledger.jsonl", "a", encoding="ascii") as fh:
        fh.write(json.dumps({"at": " " * 64, "event": "reaped", "kind": "held", "ticket": "t030", "pid": 1}) + "\n")
    v, _ = evaluate(tmp_path, "r10evalws", win, hs)
    assert v["verdict"] == "INCONCLUSIVE" and "unknown evidence" in v["reason"], v


# ---------------------------------------------------------------------------------------------------------------------------
# round r8 (sol r5 on 6f792d35): the driver's own window loop on a simulated clock. The parser cuts its functions, its settings and the
# window part of its main `try` out of the script; only the clock ([DateTime]::UtcNow), the jitter's seed and the I/O are replaced. No sleep is
# real, so a pause or a clock step can be put at every point of a window. Each case is one window; its times are ms from the window start.
# ---------------------------------------------------------------------------------------------------------------------------
_SIM_CLOCK = " ".join([
    "using System; public static class Sim {",
    "public static long True, Offset, PerRead, PauseAt, PauseFor, Step, HoldFrom, HoldTo; public static int Reads, StepRead;",
    "public static System.Collections.Generic.List<double> Naps = new System.Collections.Generic.List<double>();",
    "static readonly long Zero = new DateTime(2026, 1, 5, 0, 0, 0, DateTimeKind.Utc).Ticks + 1234;",    # the start has a part under 1 ms
    # the host pauses the driver once: work that crosses the instant ends later by the pause, a sleep ends no earlier than the pause does
    "static void Go(long d, bool nap) { long end = True + d; if (PauseFor > 0 && True <= PauseAt && end > PauseAt) {",
    "end = nap ? Math.Max(end, PauseAt + PauseFor) : end + PauseFor; PauseFor = 0; } True = end; }",
    "public static void Work(long d) { Go(d, false); }",
    "public static void Nap(double ms) { Naps.Add(ms); Go((long)(ms * 10000), true); }",
    "public static bool Held() { return True >= HoldFrom && True < HoldTo; }",
    "public static DateTime Read() { Reads++; if (Reads == StepRead) Offset -= Step;",
    "DateTime t = new DateTime(Zero + True + Offset, DateTimeKind.Utc); Go(PerRead, false); return t; } }",
])
_SIM_BODY = r"""
Add-Type -TypeDefinition '@CLOCK@'
function Get-SimText($Node) { return $Node.Extent.Text.Replace('[DateTime]::UtcNow', '[Sim]::Read()').Replace('New-Object System.Random', '[System.Random]::new(7)') }
$language = 'System.Management.Automation.Language.'
$top = @($ast.EndBlock.Statements)
. ([scriptblock]::Create((@($top | Where-Object { $_ -is ($language + 'FunctionDefinitionAst' -as [type]) } | ForEach-Object { Get-SimText $_ }) -join "`n")))
$defaults = [scriptblock]::Create((@($ast.ParamBlock.Parameters | Where-Object { $null -ne $_.DefaultValue } | ForEach-Object { $_.Name.Extent.Text + ' = ' + $_.DefaultValue.Extent.Text }) -join "`n"))
$settings = [scriptblock]::Create((@($top | Where-Object { $_ -is ($language + 'AssignmentStatementAst' -as [type]) } | ForEach-Object { Get-SimText $_ }) -join "`n"))
$main = @($top | Where-Object { $_ -is ($language + 'TryStatementAst' -as [type]) -and $null -ne $_.Finally -and $_.Finally.Extent.Text.Contains('revertFailed') })[0]
$inside = @($main.Body.Statements | ForEach-Object { Get-SimText $_ })
$from = 0; while (-not $inside[$from].StartsWith('$script:windowStart = [Sim]::Read()')) { $from++ }
$to = $from; while (-not $inside[$to].StartsWith('while (')) { $to++ }
$window = [scriptblock]::Create($inside[$from..$to] -join "`n")

function Start-Sleep([int]$Milliseconds) { [Sim]::Nap($Milliseconds) }
function Write-AtomicText([string]$Path, [string]$Text) { [Sim]::Work(20000); if ([Sim]::Held()) { throw 'a reader holds the switch' }; $script:simTexts.Add($Text) }
function Add-JsonLine([string]$Path, $Obj) { if ($Path -like '*ab-blocks.jsonl') { $script:simRows.Add($Obj) } else { $script:simSamples.Add($Obj) } }
function Write-HeavySlotAbFile([string]$Path, [string]$Text, [switch]$Append) { $script:attemptText += $Text }
function Test-Path($LiteralPath, $PathType) { return ($script:stopRows -gt 0 -and $script:simRows.Count -ge $script:stopRows) }    # the stop file
function Read-Feed { $script:feedRows++; return [pscustomobject]@{ utc = $script:windowStart.AddMilliseconds($script:feedRows); cpu = 20.0; temp = 60.0; watts = 40.0 } }
function Get-LiveHolders { }
function Get-MemoryProbe { return [pscustomobject]@{ commit = 70.0; phys = 60.0 } }
function Get-DiskProbe { return 500.0 }
function Get-PerfProbe { return [pscustomobject]@{ perf = $null; freq = $null } }
function Get-EventCount { return 0 }
function Get-LedgerFinding { }
function Get-ReceiptFinding { }

foreach ($case in @(Get-Content -LiteralPath '@CASES@' -Raw | ConvertFrom-Json)) {
    . $defaults
    $WindowDir = 'unused'
    foreach ($p in $case.params.PSObject.Properties) { Set-Variable -Name $p.Name -Value $p.Value }
    . $settings
    # sim* names: the window part runs in this same scope and has variables of its own ($rows, $sample, $step)
    $script:simRows = New-Object System.Collections.Generic.List[object]; $script:simSamples = New-Object System.Collections.Generic.List[object]
    $script:simTexts = New-Object System.Collections.Generic.List[string]; $script:attemptText = ''; $script:feedRows = 0; $script:feedUnknown = 0
    $script:stopRows = $case.stopRows
    [Sim]::True = 0; [Sim]::Offset = 0; [Sim]::Reads = 0; [Sim]::Naps.Clear(); [Sim]::PerRead = $case.perReadTicks
    [Sim]::PauseAt = 10000 * $case.pauseAt; [Sim]::PauseFor = 10000 * $case.pauseFor; [Sim]::HoldFrom = 10000 * $case.holdFrom; [Sim]::HoldTo = 10000 * $case.holdTo
    [Sim]::StepRead = $case.stepRead; [Sim]::Step = 10000 * $case.step
    $problem = ''; $said = @()
    try { $said = @(. $window) } catch { $problem = $_.Exception.Message }
    $reads = [Sim]::Reads
    if ($null -ne (Get-Command Write-SwitchAttempts -ErrorAction SilentlyContinue)) { Write-SwitchAttempts }
    [ordered]@{ rows = $script:simRows; samples = $script:simSamples; attempts = $script:attemptText; texts = $script:simTexts; said = $said; naps = [Sim]::Naps; reads = $reads
                problem = $problem; reason = $(if ($final) { $final.reason } else { '' }) } | ConvertTo-Json -Depth 8 -Compress
}
"""


def _simulate(tmp_path: Path, cases: list) -> list:
    """One window of the driver's own loop per case, on the simulated clock."""
    none = {"stopRows": 0, "perReadTicks": 1357, "pauseAt": 0, "pauseFor": 0, "holdFrom": 0, "holdTo": 0, "stepRead": 0, "step": 0}
    path = tmp_path / "sim-cases.json"
    path.write_text(json.dumps([{**none, **c} for c in cases]), encoding="ascii")
    out = _driver_cut(tmp_path, _SIM_BODY.replace("@CLOCK@", _SIM_CLOCK).replace("@CASES@", str(path)))
    assert out.returncode == 0, out.stdout + out.stderr
    results = [json.loads(line) for line in out.stdout.splitlines()]
    assert len(results) == len(cases), out.stdout + out.stderr
    return results


def test_the_slow_host_window_has_its_rows_wherever_the_host_pauses(tmp_path):
    # sol r5 INV-2: a pause from 10.6 s to 21.8 s left the 21.6 s window of the slow-host test with two rows where it asked for three. The same
    # window as that test, stopped by the same rows, with one pause of 1 to 25 s at every half second (the loop's sleeps and its work alike).
    params = {"Hours": SLOW_HOST["hours"], "BlockMinutes": SLOW_HOST["block_minutes"], "PollSeconds": POLL, "ProbeDelaySeconds": SLOW_HOST["probe"],
              "PostSwitchDelaySeconds": SLOW_HOST["post"], "SwitchAttemptsFile": "unused"}
    # The last part of a pause is the work between two clock readings, in ticks: 20 ms puts the second probe across 10.6 s, as on the slow host.
    pauses = [(0, 0, 1357), (10_600, 11_200, 200_000)] + [(at, length, 1357) for at in range(0, 22_000, 500) for length in (1_000, 5_000, 12_000, 25_000)]
    runs = _simulate(tmp_path, [{"params": params, "stopRows": SLOW_HOST_ROWS, "pauseAt": at, "pauseFor": length, "perReadTicks": work} for at, length, work in pauses])
    for pause, run in zip(pauses, runs):
        assert run["problem"] == "" and run["reason"] == "stop-file", (pause, run)
        assert len(run["samples"]) <= len(run["rows"]), ("a poll without its row, which the live wait calls a failure", pause, run)
        _assert_slow_host(run["rows"], run["samples"], _attempt_lines(run["attempts"]))
    assert len({run["rows"][1]["block"] for run in runs}) > 3, "no pause moved the second row"


def test_a_clock_step_at_any_reading_of_a_window_fails_no_oracle_of_the_retry_tests(tmp_path):
    # sol r5 INV-1: the clock steps back 3, 25 or 49 ms (CLOCK_STEP also covers the stamps' millisecond cut) at each reading of a window of 0.12 s
    # blocks whose switch is held over two block edges, or lets go just past the second. Judged as test_r5_A8 judges its live window.
    block_s = 0.12
    params = {"Hours": 0.45 / 3600, "BlockMinutes": block_s / 60, "PollSeconds": POLL, "SwitchAttemptsFile": "unused"}
    holds = [{"params": params, "holdFrom": 60, "holdTo": to} for to in (236, 241, 246, 256)]
    cases = [{**hold, "stepRead": at, "step": ms} for hold, whole in zip(holds, _simulate(tmp_path, holds)) for at in range(2, whole["reads"] + 1) for ms in (3, 25, 49)]
    chose_later = refused_later = 0
    for case, run in zip(cases, _simulate(tmp_path, cases)):
        rows, attempts = run["rows"], _attempt_lines(run["attempts"])
        assert run["problem"] == "" and len(rows) >= 2, (case, run)
        row = next(r for r in rows if r["block"] > 0)
        refused = _assert_landed_after_refusals(row, attempts)
        owed = _block_at(refused - CLOCK_STEP, _parse_iso(row["windowStartUtc"]), block_s)
        assert row["block"] >= owed, f"block {row['block']} was applied after block {owed} was due: {case} {row}"
        _assert_landed_blocks(rows, attempts, block_s)
        _assert_blocks_fit_their_stamps(rows, block_s, attempts)
        chose_later += any(a["choseTicks"] // 1_200_000 > a["dueTicks"] // 1_200_000 for a in attempts if a["result"] == "landed")
        refused_later += refused > _parse_iso(_landed(attempts, row["block"])["dueUtc"])
    assert chose_later and refused_later, ("the sweep never put a step across a block edge, or never between a refusal and its retry", chose_later, refused_later)


def test_the_attempts_seam_changes_no_reading_sleep_row_or_switch_text_of_the_window(tmp_path):
    # The driver with and without -SwitchAttemptsFile, on a clock that only sleeps and writes move: everything the window does is equal, and the
    # seam reads the clock no more often (an attempt's end is the one reading taken after it either way).
    slow = {"Hours": 20 / 3600, "BlockMinutes": 0.07, "PollSeconds": POLL, "ProbeDelaySeconds": 5.0, "PostSwitchDelaySeconds": 0.2}
    short = {"Hours": 3 / 3600, "BlockMinutes": 0.01, "PollSeconds": POLL}
    cases = [{"params": short}, {"params": slow}, {"params": slow, "pauseAt": 10_600, "pauseFor": 11_200}, {"params": short, "holdFrom": 100, "holdTo": 1_900},
             {"params": {**short, "SwitchRetrySeconds": 0.5}, "holdFrom": 100, "holdTo": 60_000}]    # the last one gives up
    cases = [{**c, "perReadTicks": 0} for c in cases]
    runs = _simulate(tmp_path, cases + [{**c, "params": {**c["params"], "SwitchAttemptsFile": "unused"}} for c in cases])
    for case, off, on in zip(cases, runs, runs[len(cases):]):
        assert off["attempts"] == "" and off["reads"] > 0 and off["naps"] and off["rows"] and off["texts"], (case, off)
        refused = sum(a["result"] == "refused" for a in _attempt_lines(on["attempts"]))    # a retry with a record reads once more: its pause
        assert off["reads"] <= on["reads"] <= off["reads"] + refused and _attempt_lines(on["attempts"]), (case, off["reads"], on["reads"])
        for row in on["rows"]:      # a row's written stamp IS the end of the attempt that landed its block: nothing stands between them
            assert row["switchWrittenUtc"] == _landed(_attempt_lines(on["attempts"]), row["block"])["endUtc"], (case, row)
        same = [{k: v for k, v in run.items() if k not in ("reads", "attempts")} for run in (off, on)]
        assert same[0] == same[1], (case, same)
    # the first window's switch texts as a literal (the driver's own pid and start ticks aside), so a shift both arms share is seen too
    head = {"schema": "heavy-slot-ab.v1", "windowStartUtc": "2026-01-05T00:00:00.000Z", "endUtc": "2026-01-05T00:00:03.000Z"}
    writes = ((0, "A", 1, "00.000"), (1, "B", 2, "00.600"), (2, "A", 1, "01.200"), (3, "B", 2, "01.800"), (4, "A", 1, "02.400"))
    wanted = [{**head, "block": b, "state": s, "count": c, "updatedUtc": f"2026-01-05T00:00:{at}Z"} for b, s, c, at in writes]
    assert [{k: v for k, v in json.loads(t).items() if k not in ("driverPid", "driverStartTicks")} for t in runs[0]["texts"]] == wanted
    assert [run["problem"] for run in runs[:len(cases)]] == ["", "", "", "", "a reader holds the switch"], [run["problem"] for run in runs]
