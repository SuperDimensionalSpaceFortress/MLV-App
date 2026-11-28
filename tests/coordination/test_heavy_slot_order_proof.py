"""VENUE-STAGE-HEAVY-SLOT-RESERVE-FOR-VENUE-CHAINS-1 r6 (Grok G4): the live proof of the stage's order must be able to FAIL.

heavy-slot's ledger admit line carries the class a ticket asked for and the wait, not the order it got, so the old "the admit line proves the
order" text read the same on success and on failure. tools/coordination/heavy-slot-order-proof.ps1 reads a ledger FILE (here a fixture under
tmp_path; nothing under C:\\ProgramData\\HeavySlot is touched) and prints HEAVY_SLOT_ORDER_PROOF verdict=<ahead|not-ahead|ORDER_UNOBSERVED|unknown>.
Each verdict has a fixture, and a mutant that maps a verdict wrongly is red (HEAVY_SLOT_ORDER_PROOF_SCRIPT points the file at a mutant).

The wording rows below are a supplement: they pin that the three sites no longer say "for good" without the WaitForExit-timeout condition and
that none of them calls the admit line the proof of order.
"""

import json
import os
import re
import shutil
import subprocess
from datetime import datetime, timedelta, timezone
from pathlib import Path

import pytest

# HEAVY_SLOT_ORDER_PROOF_REPO points the file at another checkout (the RED proof runs it against the base commit's tree).
REPO = Path(os.environ.get("HEAVY_SLOT_ORDER_PROOF_REPO") or Path(__file__).resolve().parents[2])
SCRIPT = Path(os.environ.get("HEAVY_SLOT_ORDER_PROOF_SCRIPT") or REPO / "tools" / "coordination" / "heavy-slot-order-proof.ps1")
PWSH = shutil.which("pwsh.exe") or shutil.which("pwsh")
T0 = datetime(2026, 11, 28, 12, 0, 0, tzinfo=timezone.utc)
STAGE = "mlv:venue-stage:CARD-X-1"
SHARED = "mlv:CARD-Y-1:pytest"

needs_pwsh = pytest.mark.skipif(not PWSH, reason="pwsh is not on PATH")


def _tid(enq: datetime, suffix: str) -> str:
    return enq.strftime("%Y%m%dT%H%M%S") + f"{enq.microsecond // 1000:03d}Z-{suffix}-aabbcc"


def _admit(enq: datetime, at: datetime, suffix: str, klass: str, label: str = SHARED) -> tuple:
    ticket = _tid(enq, suffix)
    line = {"at": at.strftime("%Y-%m-%dT%H:%M:%S.%f") + "0Z", "event": "admit", "ticket": ticket, "label": label, "class": klass,
            "recovered": False, "admission": "clean", "waitedMs": int((at - enq).total_seconds() * 1000), "settleMs": 0, "samples": 1}
    return ticket, json.dumps(line, separators=(",", ":"))


def _run(tmp_path: Path, lines: list, ticket: str, ledger: Path = None) -> tuple:
    path = ledger or tmp_path / "ledger.jsonl"
    if ledger is None:
        path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(SCRIPT),
                           "-LedgerPath", str(path), "-TicketId", ticket], capture_output=True, text=True, timeout=120, check=False)
    found = [ln for ln in done.stdout.splitlines() if ln.startswith("HEAVY_SLOT_ORDER_PROOF ")]
    assert len(found) == 1, done.stdout + done.stderr
    fields = dict(re.findall(r"(\w+)=(\S+)", found[0]))
    return fields["verdict"], done.returncode, fields


def _stage(enq_min: float = 0, admit_min: float = 1) -> tuple:
    return _admit(T0 + timedelta(minutes=enq_min), T0 + timedelta(minutes=admit_min), "100", "exclusive-short", STAGE)


@needs_pwsh
def test_ahead_when_an_older_young_shared_ticket_was_still_queued_at_the_stage_admit(tmp_path) -> None:
    stage, stage_line = _stage(0, 1)
    _, older_line = _admit(T0 - timedelta(minutes=10), T0 + timedelta(minutes=5), "200", "shared")
    verdict, code, fields = _run(tmp_path, [older_line, stage_line], stage)
    assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, "1")


@needs_pwsh
def test_not_ahead_when_an_older_young_shared_ticket_was_admitted_first_while_the_stage_waited(tmp_path) -> None:
    stage, stage_line = _stage(0, 3)
    _, older_line = _admit(T0 - timedelta(minutes=10), T0 + timedelta(minutes=0.5), "200", "shared")
    assert _run(tmp_path, [older_line, stage_line], stage)[:2] == ("not-ahead", 1)


@needs_pwsh
def test_order_unobserved_when_nothing_older_was_queued_and_it_is_never_a_success(tmp_path) -> None:
    stage, stage_line = _stage()
    verdict, code, _ = _run(tmp_path, [stage_line], stage)
    assert (verdict, code) == ("ORDER_UNOBSERVED", 3)


@needs_pwsh
@pytest.mark.parametrize("name, enq_min, admit_min, klass", [
    ("older-shared-admitted-before-the-stage-enqueued", -10, -1, "shared"),
    ("older-shared-already-60-min-old-at-the-stage-admit", -60, 5, "shared"),
    ("younger-shared-admitted-after-the-stage", 0.5, 6, "shared"),
    ("older-exclusive-short-is-not-a-shared-ticket", -10, 5, "exclusive-short"),
])
def test_tickets_that_do_not_prove_an_order_stay_order_unobserved(tmp_path, name, enq_min, admit_min, klass) -> None:
    stage, stage_line = _stage(0, 1)
    _, other = _admit(T0 + timedelta(minutes=enq_min), T0 + timedelta(minutes=admit_min), "200", klass)
    assert _run(tmp_path, [other, stage_line], stage)[:2] == ("ORDER_UNOBSERVED", 3), name


@needs_pwsh
def test_unknown_for_an_unreadable_ledger(tmp_path) -> None:
    assert _run(tmp_path, [], _tid(T0, "100"), ledger=tmp_path)[:2] == ("unknown", 4)  # a directory cannot be read as a file
    assert _run(tmp_path, [], _tid(T0, "100"), ledger=tmp_path / "missing.jsonl")[:2] == ("unknown", 4)


@needs_pwsh
def test_unknown_when_the_ticket_has_no_admit_line_or_was_admitted_as_shared(tmp_path) -> None:
    _, other = _admit(T0 - timedelta(minutes=10), T0 + timedelta(minutes=5), "200", "shared")
    assert _run(tmp_path, [other, "not json {"], _tid(T0, "100"))[:2] == ("unknown", 4)
    plain, plain_line = _admit(T0, T0 + timedelta(minutes=1), "100", "shared", STAGE)
    verdict, code, fields = _run(tmp_path, [other, plain_line], plain)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "admit-class-is-shared")


@needs_pwsh
def test_unknown_when_the_ledger_contradicts_itself(tmp_path) -> None:
    stage, stage_line = _stage(0, 3)
    _, queued = _admit(T0 - timedelta(minutes=10), T0 + timedelta(minutes=5), "200", "shared")
    _, first = _admit(T0 - timedelta(minutes=9), T0 + timedelta(minutes=1), "300", "shared")
    assert _run(tmp_path, [queued, first, stage_line], stage)[:2] == ("unknown", 4)


@needs_pwsh
def test_the_proof_tolerates_garbage_lines_and_a_blank_tail(tmp_path) -> None:
    stage, stage_line = _stage(0, 1)
    _, older_line = _admit(T0 - timedelta(minutes=10), T0 + timedelta(minutes=5), "200", "shared")
    assert _run(tmp_path, ["", "{broken", older_line, '{"event":"admit","ticket":"x"}', stage_line, ""], stage)[:2] == ("ahead", 0)


# ---- wording rows (supplement): the corrected claims at all three sites ----

SITES = {
    "assembler": REPO / "tools" / "profiling" / "bachelor" / "playback-attr-3-cuda-assemble.ps1",
    "build_guard": REPO / "tools" / "coordination" / "build-guard.ps1",
    "doctrine_note": REPO / "doctrine-outbox" / "20261128-venue-stage-exclusive-short-heavy-slot.md",
}


@pytest.mark.parametrize("site", sorted(SITES))
def test_no_site_claims_an_unconditional_demotion_for_good(site) -> None:
    text = re.sub(r"\s*\n#\s*", " ", SITES[site].read_text(encoding="utf-8")) if site != "doctrine_note" else SITES[site].read_text(encoding="utf-8")
    assert not re.search(r"past 15 min[^.]{0,60}(for good)", text), f"{site} still says a unit past 15 min demotes for good"
    assert re.search(r"WaitForExit-timeout path", text, re.I), f"{site} does not name the timeout-only path"
    assert re.search(r"last 15 s wait", text, re.I), f"{site} does not name the case that escapes the demotion"


@pytest.mark.parametrize("site", ["build_guard", "doctrine_note"])
def test_the_admit_line_is_named_the_ask_and_the_wait_never_the_proof_of_order(site) -> None:
    text = SITES[site].read_text(encoding="utf-8")
    assert not re.search(r"admit line[^.]{0,80}(stays the proof|is the proof|proves the order)", text), site
    assert "ORDER_UNOBSERVED" in text and "heavy-slot-order-proof.ps1" in text, site
    assert re.search(r"waitedMs", text) and re.search(r"not (the )?order", text), site
