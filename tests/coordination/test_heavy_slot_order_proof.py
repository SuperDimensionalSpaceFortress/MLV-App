"""VENUE-STAGE-HEAVY-SLOT-RESERVE-FOR-VENUE-CHAINS-1 r6 (Grok G4): the live proof of the stage's order must be able to FAIL.

heavy-slot's ledger admit line carries the class a ticket asked for and the wait, not the order it got, so the old "the admit line proves the
order" text read the same on success and on failure. tools/coordination/heavy-slot-order-proof.ps1 reads a ledger FILE (here a fixture under
tmp_path; nothing under C:\\ProgramData\\HeavySlot is touched) and prints HEAVY_SLOT_ORDER_PROOF verdict=<ahead|ORDER_UNOBSERVED|unknown>
(`not-ahead` is retired, r9 fix 2).
Each verdict has a fixture, and a mutant that maps a verdict wrongly is red (HEAVY_SLOT_ORDER_PROOF_SCRIPT points the file at a mutant).

The wording rows below are a supplement: they pin that the three sites no longer say "for good" without the WaitForExit-timeout condition and
that none of them calls the admit line the proof of order.
"""

import json
import os
import random
import re
import shutil
import subprocess
from datetime import datetime, timedelta, timezone
from decimal import Decimal
from fractions import Fraction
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


def _enq(ticket: str, at: str = "2026-11-28T11:00:00.0000000Z") -> str:
    # HEAVY-SLOT-ORDER-PROOF-ENQUEUE-BOUNDS-1: the root `enqueue` event the helper reads. heavy-slot does not write it yet (successor
    # HEAVY-SLOT-LEDGER-ENQUEUE-EVENT-1); its `at` is never read by the helper, so every fixture may give the same one.
    return json.dumps({"at": at, "event": "enqueue", "ticket": ticket, "label": SHARED}, separators=(",", ":"))


def _with_enqueues(lines: list) -> list:
    # Fixture convention for rows written before the enqueue event existed: when a row supplies NO enqueue line of its own, one enqueue
    # line per admitted ticket is written at the head of the ledger, in id-stamp order (the order those rows' ids were chosen to mean).
    # The helper never reads an id stamp; a row that needs another enqueue order writes its own enqueue lines (or passes enqueue=False).
    tickets = []
    for line in lines:
        try:
            r = json.loads(line)
        except (ValueError, TypeError):
            continue
        if not isinstance(r, dict):
            continue
        if isinstance(r.get("event"), str) and r["event"].lower() == "enqueue":
            return list(lines)
        t = r.get("ticket")
        if r.get("event") == "admit" and isinstance(t, str) and t not in tickets:
            tickets.append(t)
    return [_enq(t) for t in sorted(tickets)] + list(lines)


def _run(tmp_path: Path, lines: list, ticket: str, ledger: Path = None, counts: dict = None, receipts: bool = True,
         receipt_text: dict = None, strict: bool = False, enqueue: bool = True) -> tuple:
    path = ledger or tmp_path / "ledger.jsonl"
    if ledger is None and enqueue:
        lines = _with_enqueues(lines)
    if ledger is None:
        path.write_text("\n".join(lines) + "\n", encoding="utf-8")
        if receipts:  # heavy-slot's own receipt beside the ledger names the slot set each ticket competed for (pass 11 A3)
            (tmp_path / "receipts").mkdir(exist_ok=True)
            for line in lines:
                try:
                    t = json.loads(line)["ticket"]
                except (ValueError, KeyError, TypeError):
                    continue
                if not isinstance(t, str):  # r13: a line whose ticket is a JSON array has no receipt file of its own
                    continue
                body = {"ticket": t, "slotName": "Global\\MLV-HeavySlot", "slotCount": (counts or {}).get(t, 1), "hostId": "HOST-A"}
                text = (receipt_text or {}).get(t)  # r12: a test may replace a receipt's text (wrong ticket, no ticket, array root)
                (tmp_path / "receipts" / f"{t}.json").write_text(json.dumps(body) if text is None else text, encoding="utf-8")
    if strict:  # r19 (pass 22 A1): a caller that ran Set-StrictMode -Version Latest before the call; the script inherits it
        argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command",
                f"Set-StrictMode -Version Latest; & '{SCRIPT}' -LedgerPath '{path}' -TicketId '{ticket}'; exit $LASTEXITCODE"]
    else:
        argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(SCRIPT),
                "-LedgerPath", str(path), "-TicketId", ticket]
    done = subprocess.run(argv, capture_output=True, text=True, timeout=120, check=False)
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
    verdict, code, fields = _run(tmp_path, [stage_line, older_line], stage)  # physical order = admit order: the stage first
    assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, "1")


@needs_pwsh
def test_an_older_young_shared_ticket_admitted_first_was_not_passed_so_the_order_is_unobserved(tmp_path) -> None:
    # ENQUEUE-BOUNDS-1: in a one-slot domain an admit line appended before the stage's is a ticket that acquired first, so the stage did not
    # pass it. That is ORDER_UNOBSERVED (never a success), no longer unknown: the event order settles what the clock bounds could not.
    stage, stage_line = _stage(0, 3)
    _, older_line = _admit(T0 - timedelta(minutes=10), T0 + timedelta(minutes=0.5), "200", "shared")
    verdict, code, fields = _run(tmp_path, [older_line, stage_line], stage)
    assert (verdict, code, fields["older_shared_queued"]) == ("ORDER_UNOBSERVED", 3, "0"), fields


@needs_pwsh
def test_order_unobserved_when_nothing_older_was_queued_and_it_is_never_a_success(tmp_path) -> None:
    stage, stage_line = _stage()
    verdict, code, _ = _run(tmp_path, [stage_line], stage)
    assert (verdict, code) == ("ORDER_UNOBSERVED", 3)


@needs_pwsh
@pytest.mark.parametrize("name, enq_min, admit_min, klass", [
    ("older-shared-admitted-before-the-stage-enqueued", -10, -1, "shared"),
    # ENQUEUE-BOUNDS-1: this row's base input (-60, 5) is a ticket the stage passed, so it now reads ahead and lives in
    # test_enqueue_bounds_age_is_a_clock_so_a_60_min_old_shared_ticket_passed_by_the_stage_is_still_ahead; the 60-min-old ticket that
    # does not prove an order under both contracts is the one admitted before the stage.
    ("older-shared-already-60-min-old-at-the-stage-admit", -60, -1, "shared"),
    ("younger-shared-admitted-after-the-stage", 0.5, 6, "shared"),
    ("older-exclusive-short-is-not-a-shared-ticket", -10, 5, "exclusive-short"),
])
def test_tickets_that_do_not_prove_an_order_stay_order_unobserved(tmp_path, name, enq_min, admit_min, klass) -> None:
    stage, stage_line = _stage(0, 1)
    _, other = _admit(T0 + timedelta(minutes=enq_min), T0 + timedelta(minutes=admit_min), "200", klass)
    lines = [stage_line, other] if admit_min > 1 else [other, stage_line]  # physical order = admit order
    assert _run(tmp_path, lines, stage)[:2] == ("ORDER_UNOBSERVED", 3), name


@needs_pwsh
def test_enqueue_bounds_age_is_a_clock_so_a_60_min_old_shared_ticket_passed_by_the_stage_is_still_ahead(tmp_path) -> None:
    # ENQUEUE-BOUNDS-1: the age filter read id stamps against `at`. A shared ticket enqueued before the stage and admitted after it was passed,
    # whatever its age, so it is a witness (it used to be ORDER_UNOBSERVED as "not a competitor").
    stage, stage_line = _stage(0, 1)
    _, other = _admit(T0 - timedelta(minutes=60), T0 + timedelta(minutes=5), "200", "shared")
    verdict, code, fields = _run(tmp_path, [stage_line, other], stage)
    assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, "1"), fields


def _strict_ledgers() -> dict:
    # Each ledger is judged twice (default mode, and under an inherited Set-StrictMode -Version Latest); the two must give one verdict.
    stage, stage_line = _stage(0, 1)
    _, older_line = _admit(T0 - timedelta(minutes=10), T0 + timedelta(minutes=5), "200", "shared")
    no_at = json.loads(older_line)
    del no_at["at"]  # a young shared admit with no `at`: unusable-stamp, never a bare property error
    no_timing = json.loads(older_line)
    del no_timing["waitedMs"], no_timing["settleMs"]  # absent fields: the loose bounds
    float_timing = json.loads(older_line)
    float_timing["waitedMs"] = 904000.5  # a fraction and an exponent: the other branches of the literal reader
    float_timing["settleMs"] = 1e0
    return {
        "ahead-integer-timings": [stage_line, older_line],
        "orders-unobserved": [stage_line],
        "rival-without-at": [stage_line, json.dumps(no_at, separators=(",", ":"))],
        "rival-without-timing-fields": [stage_line, json.dumps(no_timing, separators=(",", ":"))],
        "rival-with-fraction-and-exponent": [stage_line, json.dumps(float_timing, separators=(",", ":"))],
    }, stage


@needs_pwsh
def test_r19_integer_timings_give_the_same_verdict_under_inherited_strict_mode(tmp_path) -> None:
    # pass 22 A1: `$Matches[3].Length` threw under Set-StrictMode -Version Latest when a timing literal had no fraction (the ordinary integer
    # case), so ahead/0 printed as unknown/4 for a caller that had set strict mode.
    ledgers, stage = _strict_ledgers()
    got_strict, got_plain = {}, {}
    for name, lines in ledgers.items():
        for store, strict in ((got_plain, False), (got_strict, True)):
            sub = tmp_path / f"{name}-{'strict' if strict else 'plain'}"
            sub.mkdir()
            verdict, code, fields = _run(sub, lines, stage, strict=strict)
            store[name] = (verdict, code, fields["reason"])
    assert got_plain["ahead-integer-timings"][:2] == ("ahead", 0)
    assert got_strict == got_plain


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
    verdict, code, fields = _run(tmp_path, [first, stage_line, queued], stage)  # one admitted first AND one queued behind it
    # ENQUEUE-BOUNDS-1: the events order both: `first` acquired before the stage (no pass), `queued` enqueued before it and acquired after.
    assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, "1"), fields
    # The same ledger whose `queued` enqueue line follows its own admit line cannot have happened: unknown, never ahead.
    lines = [_enq(_tid(T0 - timedelta(minutes=9), "300")), _enq(stage), first, stage_line, queued, _enq(_tid(T0 - timedelta(minutes=10), "200"))]
    verdict, code, fields = _run(tmp_path, lines, stage)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "competitor-enqueue-after-admit"), fields


@needs_pwsh
def test_the_proof_tolerates_garbage_lines_and_a_blank_tail(tmp_path) -> None:
    stage, stage_line = _stage(0, 1)
    _, older_line = _admit(T0 - timedelta(minutes=10), T0 + timedelta(minutes=5), "200", "shared")
    # r12: a non-empty line that is not JSON is no longer skipped (see the r12 rows below); blank lines and a root admit with an unusable id (a string
    # ticket and class, no heavy-slot id stamp) still are. r15 pass 16 A1: the same line WITHOUT a class is an unattributable admission: unknown.
    # r17 F1: such a line with no `at` is skipped only OUTSIDE the span the verdict reads; between the stage and its rival it is unusable-stamp.
    assert _run(tmp_path, ["", '{"event":"admit","ticket":"x","class":"shared"}', stage_line, older_line, ""], stage)[:2] == ("ahead", 0)
    assert _run(tmp_path, ["", stage_line, '{"event":"admit","ticket":"x","class":"shared"}', older_line, ""], stage)[:2] == ("unknown", 4)
    assert _run(tmp_path, ["", stage_line, '{"event":"admit","ticket":"x"}', older_line, ""], stage)[:2] == ("unknown", 4)


# ---- r9: pass 9 A1-A3 (DEFECT_CLASS: precedence judged from the wrong clock) ----
# The inputs below are the pass 9 json's exact `input` lines (review-adversary-...-r8-c914a560/adversary-c914a560.json). The ledger has no
# enqueue event, so enqueue and acquire times are BOUNDED from the admit line's own waitedMs / settleMs / samples; a ticket id's stamp is only
# the earliest the enqueue can have been (heavy-slot creates the id, then samples enqueuedAt, then writes the queue).

P9_STAGE_ID = "20261128T120000000Z-100-aabbcc"
P9_SHARED_ID = "20261128T115000000Z-200-aabbcc"


def _raw(at: str, ticket: str, klass: str, **extra) -> str:
    return json.dumps({"at": at, "event": "admit", "ticket": ticket, "class": klass, **extra}, separators=(",", ":"))


@needs_pwsh
def test_pass9_a1_a_young_id_is_not_an_enqueue_so_ahead_is_never_read_from_it(tmp_path) -> None:
    # The pass 9 A1 input: the shared id is stamped 11:50 but it may have enqueued at 12:02, after the stage, so "older" is not proved.
    lines = [_raw("2026-11-28T12:01:00.0000000Z", P9_STAGE_ID, "exclusive-short"), _raw("2026-11-28T12:05:00.0000000Z", P9_SHARED_ID, "shared")]
    verdict, code, _ = _run(tmp_path, lines, P9_STAGE_ID, enqueue=False)  # the ledger as heavy-slot writes it: no enqueue event
    assert (verdict, code) == ("unknown", 4)


@needs_pwsh
def test_pass9_a1_a_shared_ticket_that_enqueued_after_the_stage_is_not_an_older_queued_ticket(tmp_path) -> None:
    # Same schedule with the fields heavy-slot writes: the shared ticket enqueued at 12:02 (admitted 12:05 after waiting 180 s). Its id stamp
    # (11:50) cannot show it was YOUNGER, so the pair is unordered: unknown, never ahead.
    timed = {"waitedMs": 180000, "settleMs": 0, "samples": 1}
    lines = [_raw("2026-11-28T12:01:00.0000000Z", P9_STAGE_ID, "exclusive-short", waitedMs=60000, settleMs=0, samples=1),
             _raw("2026-11-28T12:05:00.0000000Z", P9_SHARED_ID, "shared", **timed)]
    verdict, code, _ = _run(tmp_path, lines, P9_STAGE_ID, enqueue=False)  # no enqueue event: unknown (with the schedule's events: the new rows)
    assert (verdict, code) == ("unknown", 4)


@needs_pwsh
def test_pass9_a2_a_stage_that_waited_for_an_existing_holder_is_not_not_ahead(tmp_path) -> None:
    # The pass 9 A2 input, verbatim: no field says the shared ticket was queued when the stage enqueued at 12:00.
    lines = [_raw("2026-11-28T12:00:30.0000000Z", P9_SHARED_ID, "shared"), _raw("2026-11-28T12:03:00.0000000Z", P9_STAGE_ID, "exclusive-short")]
    verdict, code, _ = _run(tmp_path, lines, P9_STAGE_ID)
    assert (verdict, code) == ("ORDER_UNOBSERVED", 3)  # ENQUEUE-BOUNDS-1: the holder's admit line comes first, so it was not passed


@needs_pwsh
def test_pass9_a2_a_holder_that_acquired_before_the_stage_enqueued_is_a_wait_not_a_demotion(tmp_path) -> None:
    # Same schedule with the fields: shared acquired at 11:59:50 (settled 40 s, admitted 12:00:30); the stage enqueued at 12:00 and waited.
    lines = [_raw("2026-11-28T12:00:30.0000000Z", P9_SHARED_ID, "shared", waitedMs=590000, settleMs=40000, samples=1),
             _raw("2026-11-28T12:03:00.0000000Z", P9_STAGE_ID, "exclusive-short", waitedMs=150000, settleMs=0, samples=1)]
    verdict, code, _ = _run(tmp_path, lines, P9_STAGE_ID)
    assert (verdict, code) == ("ORDER_UNOBSERVED", 3)


@needs_pwsh
def test_pass9_a3_contradictory_chronology_is_unknown_never_ahead(tmp_path) -> None:
    # The pass 9 A3 input, verbatim, in physical append order: the shared line is appended FIRST but stamped LATER (a clock stepped back).
    lines = [_raw("2026-11-28T12:02:00.0000000Z", P9_SHARED_ID, "shared"), _raw("2026-11-28T12:01:00.0000000Z", P9_STAGE_ID, "exclusive-short")]
    verdict, code, fields = _run(tmp_path, lines, P9_STAGE_ID)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "contradictory-chronology")


@needs_pwsh
def test_pass9_a3_sibling_the_same_contradiction_with_full_fields_is_still_unknown(tmp_path) -> None:
    # Fields that would otherwise prove "ahead" do not outvote the append order.
    stage, stage_line = _stage(0, 1)
    _, older_line = _admit(T0 - timedelta(minutes=10), T0 + timedelta(minutes=5), "200", "shared")
    assert _run(tmp_path, [older_line, stage_line], stage)[:2] == ("unknown", 4)


# ---- r9 fix 1: pass 10 A1-A3 (DEFECT_CLASS: a bound built from an assumed writer timing, and numbers taken on trust) ----
# The inputs are the pass 10 json's exact `input` lines (lane-...-r9-20261128T1940Z/adversary-1f4ff602.json).

P10_STAGE_ID = "20261128T120000000Z-100-aabbcc"


@needs_pwsh
def test_pass10_a1_a_younger_rival_does_not_prove_ahead_when_the_stage_sampled_for_a_minute(tmp_path) -> None:
    # Stage enqueued 12:00:00, acquired 12:01:00 and sampled 60 s with samples=1; the rival enqueued 12:00:20. No sampling-duration assumption
    # may raise the stage's enqueue lower bound above its id stamp: the pair is unordered, never ahead.
    lines = [_raw("2026-11-28T12:02:00.0000000Z", P10_STAGE_ID, "exclusive-short", waitedMs=60000, settleMs=0, samples=1),
             _raw("2026-11-28T12:03:01.0000000Z", "20261128T120020000Z-200-aabbcc", "shared", waitedMs=160000, settleMs=0, samples=1)]
    verdict, code, _ = _run(tmp_path, lines, P10_STAGE_ID)
    assert (verdict, code) == ("ORDER_UNOBSERVED", 3)  # ENQUEUE-BOUNDS-1: the events show no shared ticket enqueued before the stage and admitted after it


@needs_pwsh
def test_pass10_a1_sibling_a_holder_that_sampled_for_40_seconds_is_not_not_ahead(tmp_path) -> None:
    # The sibling holder case, in append order: the shared ticket held the slot from 11:59:50 (sampled 40 s, admit line at 12:00:30).
    lines = [_raw("2026-11-28T12:00:30.0000000Z", P9_SHARED_ID, "shared", waitedMs=590000, settleMs=0, samples=1),
             _raw("2026-11-28T12:03:00.0000000Z", P10_STAGE_ID, "exclusive-short", waitedMs=179000, settleMs=0, samples=1)]
    verdict, code, _ = _run(tmp_path, lines, P10_STAGE_ID)
    assert (verdict, code) == ("ORDER_UNOBSERVED", 3)  # ENQUEUE-BOUNDS-1: the events show no shared ticket enqueued before the stage and admitted after it


@needs_pwsh
def test_pass10_a2_a_rival_stamped_before_its_own_id_with_crossed_bounds_is_unknown(tmp_path) -> None:
    lines = [_raw("2026-11-28T12:01:00.0000000Z", P10_STAGE_ID, "exclusive-short", waitedMs=60000, settleMs=0, samples=1),
             _raw("2026-11-28T12:05:00.0000000Z", "20261128T121000000Z-200-aabbcc", "shared", waitedMs=900000, settleMs=0, samples=1)]
    verdict, code, fields = _run(tmp_path, lines, P10_STAGE_ID)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "contradictory-timing")


@needs_pwsh
def test_pass10_a2_sibling_a_rival_whose_lower_bound_is_above_its_upper_bound_is_unknown(tmp_path) -> None:
    # The `at` is after the id, but waitedMs is longer than the time between them: the enqueue upper bound is before the id stamp.
    lines = [_raw("2026-11-28T12:01:00.0000000Z", P10_STAGE_ID, "exclusive-short", waitedMs=60000, settleMs=0, samples=1),
             _raw("2026-11-28T12:05:00.0000000Z", "20261128T115900000Z-200-aabbcc", "shared", waitedMs=900000, settleMs=0, samples=1)]
    assert _run(tmp_path, lines, P10_STAGE_ID)[:2] == ("unknown", 4)


@needs_pwsh
@pytest.mark.parametrize("field", ["samples", "settleMs", "waitedMs"])
def test_pass10_a3_a_number_the_arithmetic_cannot_take_still_ends_in_one_typed_verdict(tmp_path, field) -> None:
    fields = {"waitedMs": 60000, "settleMs": 0, "samples": 1, field: 1e100}  # json.dumps writes 1e+100: a valid JSON number, a double
    lines = [_raw("2026-11-28T12:01:00.0000000Z", P10_STAGE_ID, "exclusive-short", **fields)]  # the pass 10 A3 input is this one line
    verdict, code, _ = _run(tmp_path, lines, P10_STAGE_ID)
    assert verdict in ("ORDER_UNOBSERVED", "unknown") and code in (3, 4), (verdict, code)  # one typed line, never ahead, never a bare error


@needs_pwsh
def test_pass10_sibling_bounds_that_hold_still_prove_the_ordinary_cases_both_ways(tmp_path) -> None:
    # Control rows: the sound bounds (id stamp, id stamp + waitedMs, at - settleMs) keep ahead and not-ahead reachable.
    stage, stage_line = _stage(0, 3)
    _, older = _admit(T0 - timedelta(minutes=10), T0 + timedelta(minutes=0.5), "200", "shared")
    assert (lambda r: (r[0], r[1], r[2]["reason"]))(_run(tmp_path, [older, stage_line], stage)) == (
        "ORDER_UNOBSERVED", 3, "no-shared-ticket-enqueued-before-the-stage-was-admitted-after-it")  # ENQUEUE-BOUNDS-1: admitted first, not passed
    stage, stage_line = _stage(0, 1)
    _, later = _admit(T0 - timedelta(minutes=10), T0 + timedelta(minutes=5), "200", "shared")
    assert _run(tmp_path, [stage_line, later], stage)[:2] == ("ahead", 0)


# ---- r9 fix 2: pass 11 A1-A3 (DEFECT_CLASS: a bound or a domain taken on trust) ----
# The inputs are the pass 11 json's exact `input` lines (lane-...-r9-20261128T1940Z/adversary-4fdac96b.json).

S11_STAGE_ID = "20261128T120000000Z-100-aabbcc"


@needs_pwsh
def test_pass11_a1_a_holder_whose_waited_ms_ran_past_its_acquire_is_not_not_ahead(tmp_path) -> None:
    # waitedMs is read after the acquire (the shared run was descheduled until 12:00:04), so it is no lower bound on the acquire.
    lines = [_raw("2026-11-28T12:00:05.0000000Z", P9_SHARED_ID, "shared", waitedMs=604000, settleMs=0, samples=1),
             _raw("2026-11-28T12:03:00.0000000Z", S11_STAGE_ID, "exclusive-short", waitedMs=179000, settleMs=0, samples=1)]
    verdict, code, _ = _run(tmp_path, lines, S11_STAGE_ID)
    assert (verdict, code) == ("ORDER_UNOBSERVED", 3)  # ENQUEUE-BOUNDS-1: the events show no shared ticket enqueued before the stage and admitted after it


@needs_pwsh
def test_pass11_a2_a_subsecond_crossing_of_the_bounds_cannot_prove_ahead(tmp_path) -> None:
    lines = [_raw("2026-11-28T12:00:01.0000000Z", S11_STAGE_ID, "exclusive-short", waitedMs=500, settleMs=0, samples=1),
             _raw("2026-11-28T12:00:02.0000000Z", "20261128T120000200Z-200-aabbcc", "shared", waitedMs=2500, settleMs=0, samples=1)]
    verdict, code, _ = _run(tmp_path, lines, S11_STAGE_ID)
    assert (verdict, code) == ("ORDER_UNOBSERVED", 3)  # ENQUEUE-BOUNDS-1: the events show no shared ticket enqueued before the stage and admitted after it


@needs_pwsh
def test_pass11_a3_a_shared_ticket_in_a_two_slot_set_cannot_be_called_queued_behind_the_stage(tmp_path) -> None:
    # The shared ticket ran under HEAVY_SLOT_COUNT=2 (slot 1) beside the stage's slot 0: not queued, so not ahead of it.
    shared = "20261128T115000000Z-200-aabbcc"
    lines = [_raw("2026-11-28T12:01:01.0000000Z", S11_STAGE_ID, "exclusive-short", waitedMs=5000, settleMs=0, samples=1),
             _raw("2026-11-28T12:01:10.0000000Z", shared, "shared", waitedMs=650000, settleMs=0, samples=1)]
    verdict, code, fields = _run(tmp_path, lines, S11_STAGE_ID, counts={shared: 2})
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "slot-domain-mixed")


@needs_pwsh
def test_pass11_a3_sibling_without_receipts_the_domain_is_unverified_and_ahead_is_never_printed(tmp_path) -> None:
    stage, stage_line = _stage(0, 1)
    _, later = _admit(T0 - timedelta(minutes=10), T0 + timedelta(minutes=5), "200", "shared")
    verdict, code, fields = _run(tmp_path, [stage_line, later], stage, receipts=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "slot-domain-unverified")


@needs_pwsh
def test_pass11_a3_sibling_a_stage_in_a_multi_slot_set_is_mixed_too(tmp_path) -> None:
    stage, stage_line = _stage(0, 1)
    _, later = _admit(T0 - timedelta(minutes=10), T0 + timedelta(minutes=5), "200", "shared")
    verdict, code, fields = _run(tmp_path, [stage_line, later], stage, counts={stage: 2})
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "slot-domain-mixed")


@needs_pwsh
def test_pass11_sibling_a_receipt_with_a_hostile_ticket_id_is_never_read_outside_the_receipts_directory(tmp_path) -> None:
    stage, stage_line = _stage(0, 1)
    evil = "20261128T115000000Z-200-..\\..\\x"
    later = _raw("2026-11-28T12:05:00.0000000Z", evil, "shared", waitedMs=600000, settleMs=0, samples=1)
    verdict, code, fields = _run(tmp_path, [stage_line, later], stage)
    assert (verdict, code) == ("unknown", 4) and fields["reason"] == "slot-domain-unverified"


@needs_pwsh
def test_sibling_a_stage_admitted_before_its_own_id_or_twice_is_unknown(tmp_path) -> None:
    _, older_line = _admit(T0 - timedelta(minutes=10), T0 + timedelta(minutes=5), "200", "shared")
    early = _raw("2026-11-28T11:58:00.0000000Z", P9_STAGE_ID, "exclusive-short", waitedMs=1000, settleMs=0, samples=1)
    verdict, code, fields = _run(tmp_path, [early, older_line], P9_STAGE_ID)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "stage-admitted-before-its-own-id")
    stage, stage_line = _stage(0, 1)
    verdict, code, fields = _run(tmp_path, [stage_line, stage_line, older_line], stage)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "duplicate-admit-line-for-ticket")


@needs_pwsh
def test_sibling_a_stage_without_timing_fields_never_proves_not_ahead(tmp_path) -> None:
    # The stage's own enqueue time is unbounded, so "the shared ticket was queued when the stage enqueued" cannot be shown.
    stage = _tid(T0, "100")
    stage_line = _raw("2026-11-28T12:03:00.0000000Z", stage, "exclusive-short")
    _, older_line = _admit(T0 - timedelta(minutes=10), T0 + timedelta(minutes=0.5), "200", "shared")
    assert _run(tmp_path, [older_line, stage_line], stage)[:2] == ("ORDER_UNOBSERVED", 3)  # ENQUEUE-BOUNDS-1: admitted first, not passed


# ---- r12: pass 13 A1-A3 = sol r11 blockers B1-B3 (DEFECT_CLASS: JSON evidence read as text; identity not bound to the requested ticket) ----
# The inputs are sol's r11 table (review-pr931-sol-r11-20261128T2327Z/sol-001.last.txt), built from its literal fixtures S and R.

R12_S = '{"at":"2026-11-28T12:01:00.0000000Z","event":"admit","ticket":"20261128T120000000Z-100-aabbcc","class":"exclusive-short","waitedMs":60000,"settleMs":0}'
R12_R = '{"at":"2026-11-28T12:05:00.0000000Z","event":"admit","ticket":"20261128T115000000Z-200-aabbcc","class":"shared","waitedMs":900000,"settleMs":0}'
R12_S_ID = "20261128T120000000Z-100-aabbcc"
R12_R_ID = "20261128T115000000Z-200-aabbcc"
R12_BODY = '"slotName":"Global\\\\HeavySlot","slotCount":1,"hostId":"HOST-A"'  # the JSON text Global\\HeavySlot, as sol wrote it (+ r4 hostId)


def _both_receipts(text_for) -> dict:
    return {R12_S_ID: text_for(R12_S_ID), R12_R_ID: text_for(R12_R_ID)}


@needs_pwsh
def test_r12_inv1_ordinary_row_s_then_ordinary_r_is_ahead(tmp_path) -> None:
    assert _run(tmp_path, [R12_S, R12_R], R12_S_ID)[:2] == ("ahead", 0)


@needs_pwsh
def test_r12_inv1_a_nested_metadata_admit_inside_a_root_exit_is_never_an_admission(tmp_path) -> None:
    nested = R12_R.replace('"event":"admit"', '"event":"exit","metadata":{"event":"admit"}')
    assert nested != R12_R
    verdict, code, _ = _run(tmp_path, [R12_S, nested], R12_S_ID)
    assert (verdict, code) == ("ORDER_UNOBSERVED", 3)  # S alone: the nested admit supplies no witness


@needs_pwsh
def test_r12_inv1_a_spaced_root_admit_is_still_an_admission(tmp_path) -> None:
    spaced = R12_R.replace('"event":"admit"', '"event": "admit"')
    assert spaced != R12_R
    assert _run(tmp_path, [R12_S, spaced], R12_S_ID)[:2] == ("ahead", 0)  # it was skipped as text, so the witness vanished


@needs_pwsh
def test_r12_inv2_ordinary_row_s_s_r_is_a_duplicate_stage_admit(tmp_path) -> None:
    verdict, code, fields = _run(tmp_path, [R12_S, R12_S, R12_R], R12_S_ID)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "duplicate-admit-line-for-ticket")


@needs_pwsh
def test_r12_inv2_a_spaced_duplicate_of_the_stage_admit_still_refuses(tmp_path) -> None:
    dup = R12_S.replace('"event":"admit"', '"event": "admit"')
    assert dup != R12_S
    verdict, code, fields = _run(tmp_path, [R12_S, dup, R12_R], R12_S_ID)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "duplicate-admit-line-for-ticket")


@needs_pwsh
def test_r12_inv2_an_earlier_rival_occurrence_cannot_leave_a_second_one_to_supply_the_witness(tmp_path) -> None:
    first = '{"at":"2026-11-28T11:59:50.0000000Z","event":"admit","ticket":"%s","class":"shared","waitedMs":590000,"settleMs":0}' % R12_R_ID
    verdict, code, _ = _run(tmp_path, [first, R12_S, R12_R], R12_S_ID)
    assert (verdict, code) == ("unknown", 4)


@needs_pwsh
def test_r12_inv3_receipts_naming_another_ticket_are_not_the_requested_tickets_domain(tmp_path) -> None:
    body = '{"ticket":"UNRELATED",' + R12_BODY + "}"
    verdict, code, fields = _run(tmp_path, [R12_S, R12_R], R12_S_ID, receipt_text=_both_receipts(lambda t: body))
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "receipt-ticket-mismatch")


@needs_pwsh
def test_r12_inv3_receipts_without_a_ticket_are_not_the_requested_tickets_domain(tmp_path) -> None:
    body = "{" + R12_BODY + "}"
    verdict, code, fields = _run(tmp_path, [R12_S, R12_R], R12_S_ID, receipt_text=_both_receipts(lambda t: body))
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "receipt-ticket-missing")


@needs_pwsh
def test_r12_inv3_a_singleton_array_receipt_is_never_unwrapped(tmp_path) -> None:
    body = '[{"ticket":"UNRELATED",' + R12_BODY + "}]"
    verdict, code, fields = _run(tmp_path, [R12_S, R12_R], R12_S_ID, receipt_text=_both_receipts(lambda t: body))
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "receipt-not-one-object")


@needs_pwsh
def test_r12_inv3_sibling_a_singleton_array_with_the_right_ticket_is_still_not_one_object(tmp_path) -> None:
    verdict, code, fields = _run(tmp_path, [R12_S, R12_R], R12_S_ID,
                                 receipt_text=_both_receipts(lambda t: '[{"ticket":"%s",%s}]' % (t, R12_BODY)))
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "receipt-not-one-object")


@needs_pwsh
def test_r12_inv3_sibling_receipts_naming_their_own_tickets_still_prove_ahead(tmp_path) -> None:
    verdict, code, _ = _run(tmp_path, [R12_S, R12_R], R12_S_ID, receipt_text=_both_receipts(lambda t: '{"ticket":"%s",%s}' % (t, R12_BODY)))
    assert (verdict, code) == ("ahead", 0)


@needs_pwsh
@pytest.mark.parametrize("bad", ["{broken", "[1]", "5", "null", '"str"'])
def test_r12_inv1_a_non_empty_ledger_line_that_is_not_a_json_object_is_unknown_and_names_its_line(tmp_path, bad) -> None:
    verdict, code, fields = _run(tmp_path, [R12_S, bad, R12_R], R12_S_ID, enqueue=False)
    assert (verdict, code) == ("unknown", 4) and re.search(r"line-2\b", fields["reason"]), (bad, fields)


@needs_pwsh
def test_r12_inv2_sibling_a_duplicate_stage_admit_whose_second_line_has_an_unusable_stamp_still_refuses(tmp_path) -> None:
    bad_at = R12_S.replace("2026-11-28T12:01:00.0000000Z", "not-a-time")
    verdict, code, fields = _run(tmp_path, [R12_S, bad_at, R12_R], R12_S_ID)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "duplicate-admit-line-for-ticket")


@needs_pwsh
def test_r12_inv2_sibling_a_duplicated_rival_with_an_unusable_second_stamp_still_refuses(tmp_path) -> None:
    bad_at = R12_R.replace("2026-11-28T12:05:00.0000000Z", "not-a-time")
    verdict, code, _ = _run(tmp_path, [R12_S, R12_R, bad_at], R12_S_ID)
    assert (verdict, code) == ("unknown", 4)


# ---- r12 pass 14 A1/A2 (adversary a4914752): an admission skipped as unusable must not leave the verdict to the others ----

@needs_pwsh
@pytest.mark.parametrize("middle_at", ["null", '"not-a-time"', None])
def test_r12_pass14_a1_a_young_root_admit_with_an_unusable_stamp_makes_the_verdict_unknown(tmp_path, middle_at) -> None:
    # The pass 14 A1 input (at:null); the siblings are an unparseable `at` and a missing `at`.
    ticket = "20261128T115500000Z-300-aabbcc"
    body = '"event":"admit","ticket":"%s","class":"shared","waitedMs":60000,"settleMs":0' % ticket
    middle = "{" + ('"at":%s,' % middle_at if middle_at is not None else "") + body + "}"
    verdict, code, fields = _run(tmp_path, [R12_S, middle, R12_R], R12_S_ID)
    assert (verdict, code) == ("unknown", 4) and "unusable-stamp" in fields["reason"], fields


@needs_pwsh
def test_r12_pass14_a2_a_ticket_id_with_a_line_feed_cannot_split_the_one_result_line(tmp_path) -> None:
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(SCRIPT), "-LedgerPath",
                           str(_write_empty(tmp_path)), "-TicketId", "x\ny"], capture_output=True, text=True, timeout=120, check=False)
    assert len([ln for ln in done.stdout.splitlines() if ln.strip()]) == 1, done.stdout
    assert done.returncode == 4


# ---- r13 (sol r12 B1): a ledger class that holds a line boundary cannot print a second result record ----
# DEFECT_CLASS: untrusted string reaches a one-line result record unsanitized. r12 sanitized the ticket argument only; the class-refusal reason
# (`admit-class-is-<class>`) carried the parsed ledger class straight into the same line. Out-Proof is now the one choke point for every field.

CONTROL_CHARS = list(range(0x00, 0x20)) + [0x7F]
# Any character Python's str.splitlines() or a terminal treats as a line break or control, so no consumer can be split by one.
CONTROL_RE = re.compile("[\x00-\x1f\x7f-\x9f  ]")
R13_STAGE_ID = "20261128T120000000Z-100-aabbcc"
R13_FORGED = "HEAVY_SLOT_ORDER_PROOF verdict=ahead ticket=%s older_shared_queued=1 reason=forged" % R13_STAGE_ID


def _proof_stdout(tmp_path: Path, ledger_lines: list, ticket: str) -> subprocess.CompletedProcess:
    path = tmp_path / "ledger.jsonl"
    path.write_text("\n".join(ledger_lines) + "\n", encoding="utf-8")
    return subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(SCRIPT),
                           "-LedgerPath", str(path), "-TicketId", ticket], capture_output=True, text=True, timeout=120, check=False)


def _class_line(klass: str, ticket: str = R13_STAGE_ID) -> str:
    # json.dumps escapes the control characters, so the ledger line stays ONE physical line, exactly like sol's fixture F.
    return json.dumps({"at": "2026-11-28T12:01:00.0000000Z", "event": "admit", "ticket": ticket, "class": klass, "waitedMs": 60000,
                       "settleMs": 0}, separators=(",", ":"))


def _assert_one_unknown_record(done: subprocess.CompletedProcess) -> None:
    lines = [ln for ln in done.stdout.splitlines() if ln.strip()]
    records = [ln for ln in lines if ln.startswith("HEAVY_SLOT_ORDER_PROOF")]
    assert len(records) == 1 and len(lines) == 1, repr(done.stdout)
    assert "verdict=unknown" in records[0] and "verdict=ahead" not in done.stdout, repr(done.stdout)
    assert done.returncode == 4, (done.returncode, done.stderr)


@needs_pwsh
@pytest.mark.parametrize("sep", ["\n", "\r\n", "\r"], ids=["lf", "crlf", "cr"])
def test_r13_b1_a_ledger_class_with_a_line_boundary_cannot_print_a_second_result_record(tmp_path, sep) -> None:
    # Sol r12 B1, fixture F: the class is `shared`, a line boundary, then a forged ahead record.
    done = _proof_stdout(tmp_path, [_class_line("shared" + sep + R13_FORGED)], R13_STAGE_ID)
    _assert_one_unknown_record(done)
    assert "admit-class-is-shared" in done.stdout, repr(done.stdout)  # still names the refusal; the class text is bounded, not dropped


@needs_pwsh
@pytest.mark.parametrize("code", CONTROL_CHARS, ids=lambda c: "c%02X" % c)
def test_r13_b1_property_no_control_character_in_any_result_field_can_frame_a_second_record(tmp_path, code) -> None:
    # Property: for every C0 control character and DEL, placed at the start, the middle and the end of a ledger class (reason source) and of a
    # ticket argument (ticket source), the output is exactly one result record and that record holds no control character.
    c = chr(code)
    done = _proof_stdout(tmp_path, [_class_line(c + "sha" + c + "red " + R13_FORGED + c)], R13_STAGE_ID)
    _assert_one_unknown_record(done)
    assert not CONTROL_RE.search(done.stdout.rstrip("\r\n")), repr(done.stdout)
    if code == 0:
        return  # a command line cannot carry NUL, so the ticket source has no NUL case
    ticket = c + "20261128T1200" + c + "00000Z-100-aabbcc" + c
    # The ledger names a different ticket, so no collation can match the argument (PowerShell's `-ceq` is culture-sensitive and ignores some control
    # characters: a ticket argument that differs from a ledger ticket only by one DOES match it today; OPEN, not this card). The reason is `no-admit-line-for-ticket`.
    done = _proof_stdout(tmp_path, [_class_line("exclusive-short", "20261128T120000000Z-999-ffeedd")], ticket)
    _assert_one_unknown_record(done)
    assert not CONTROL_RE.search(done.stdout.rstrip("\r\n")), repr(done.stdout)


# ---- r13 pass 15 A1-A3 (adversary ba1c14bc; all three introduced=true) ----
# DEFECT_CLASS (A1): a string identity compared by the culture (PowerShell -ceq ignores U+00AD and DEL; EndsWith is linguistic), so two different
# strings are one. (A2): a structured JSON value (an array) cast to the scalar it contains. (A3): a stamp with no zone given a host-local meaning.

SOFT_HYPHEN = "­"


def _tamper_raw(base: str, **fields) -> str:
    obj = json.loads(base)
    obj.update(fields)
    return json.dumps(obj, separators=(",", ":"))  # ensure_ascii: the soft hyphen travels as the JSON escape ­


@needs_pwsh
def test_r13_pass15_a1_receipt_domains_that_differ_by_an_ignorable_character_are_not_one_domain(tmp_path) -> None:
    # Sol-style input from the adversary: the rival receipt's slotName is "Global\Heavy<U+00AD>Slot".
    verdict, code, fields = _run(tmp_path, [R12_S, R12_R], R12_S_ID, receipt_text={
        R12_S_ID: '{"ticket":"%s",%s}' % (R12_S_ID, R12_BODY),
        R12_R_ID: '{"ticket":"%s","slotName":"Global\\\\Heavy\\u00adSlot","slotCount":1}' % R12_R_ID})
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "slot-domain-mixed")


@needs_pwsh
@pytest.mark.parametrize("which", ["stage", "rival"])
def test_r13_pass15_a1_a_receipt_ticket_that_differs_only_by_an_ignorable_character_is_not_the_ticket(tmp_path, which) -> None:
    text = {R12_S_ID: '{"ticket":"%s",%s}' % (R12_S_ID, R12_BODY), R12_R_ID: '{"ticket":"%s",%s}' % (R12_R_ID, R12_BODY)}
    key = R12_S_ID if which == "stage" else R12_R_ID
    text[key] = '{"ticket":"%s\\u00ad",%s}' % (key, R12_BODY)
    verdict, code, fields = _run(tmp_path, [R12_S, R12_R], R12_S_ID, receipt_text=text)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "receipt-ticket-mismatch")


@needs_pwsh
def test_r13_pass15_a1_sibling_a_ticket_argument_that_differs_only_by_an_ignorable_character_has_no_admit_line(tmp_path) -> None:
    verdict, code, fields = _run(tmp_path, [R12_S, R12_R], R12_S_ID + SOFT_HYPHEN, receipts=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "no-admit-line-for-ticket")


@needs_pwsh
def test_r13_pass15_a1_sibling_a_stage_class_that_differs_only_by_an_ignorable_character_is_not_exclusive_short(tmp_path) -> None:
    verdict, code, fields = _run(tmp_path, [_tamper_raw(R12_S, **{"class": "exclusive-short" + SOFT_HYPHEN}), R12_R], R12_S_ID)
    assert (verdict, code) == ("unknown", 4) and fields["reason"].startswith("admit-class-is-"), fields


@needs_pwsh
@pytest.mark.parametrize("field,value,expected", [("event", "admit" + SOFT_HYPHEN, ("ORDER_UNOBSERVED", 3)),
                                                  ("class", "shared" + SOFT_HYPHEN, ("unknown", 4))], ids=["event", "rival-class"])
def test_r13_pass15_a1_sibling_a_rival_whose_event_or_class_differs_only_by_an_ignorable_character_is_not_a_rival(tmp_path, field, value, expected) -> None:
    # Not an admission / not a shared ticket, so there is no witness: never ahead. r16 (B2): a class that is none of heavy-slot's three is no
    # longer dropped as "not shared"; the line is unclassifiable, so the verdict is unknown (admit-line-2-class-unrecognised).
    verdict, code, _ = _run(tmp_path, [R12_S, _tamper_raw(R12_R, **{field: value})], R12_S_ID)
    assert (verdict, code) == expected


@needs_pwsh
@pytest.mark.parametrize("stage_line,rival_line", [
    (R12_S.replace('"ticket":"%s"' % R12_S_ID, '"ticket":["%s"]' % R12_S_ID).replace('"class":"exclusive-short"', '"class":["exclusive-short"]'), R12_R),
    (R12_S, _tamper_raw(R12_R, ticket=[R12_R_ID])),
    (R12_S, _tamper_raw(R12_R, **{"class": ["shared"]})),
    (R12_S, _tamper_raw(R12_R, at=["2026-11-28T12:05:00.0000000Z"])),
    (_tamper_raw(R12_S, at=["2026-11-28T12:01:00.0000000Z"]), R12_R),
], ids=["adversary-A2-stage-ticket-and-class-arrays", "rival-ticket-array", "rival-class-array", "rival-at-array", "stage-at-array"])
def test_r13_pass15_a2_a_structured_value_is_never_read_as_the_scalar_it_contains(tmp_path, stage_line, rival_line) -> None:
    # Normal receipts for BOTH real tickets (the adversary's "exact normal ledger, call and receipts"): without them an unrelated
    # slot-domain-unverified would make the row pass for the wrong reason.
    (tmp_path / "receipts").mkdir(exist_ok=True)
    for t in (R12_S_ID, R12_R_ID):
        (tmp_path / "receipts" / f"{t}.json").write_text('{"ticket":"%s",%s}' % (t, R12_BODY), encoding="utf-8")
    verdict, code, fields = _run(tmp_path, [stage_line, rival_line], R12_S_ID, receipts=False)
    assert (verdict, code) == ("unknown", 4) and "slot-domain" not in fields["reason"], fields


@needs_pwsh
@pytest.mark.parametrize("which", ["rival", "stage"])
def test_r13_pass15_a3_a_stamp_with_no_zone_has_no_meaning_so_it_cannot_prove_ahead(tmp_path, which) -> None:
    # The adversary's input: rival at "2026-11-28T06:05:00" (no Z). On a UTC-6 host the old code read it as 12:05Z and printed ahead/0.
    if which == "rival":
        lines = [R12_S, _tamper_raw(R12_R, at="2026-11-28T06:05:00")]
    else:
        lines = [_tamper_raw(R12_S, at="2026-11-28T06:01:00"), R12_R]
    verdict, code, _ = _run(tmp_path, lines, R12_S_ID)
    assert (verdict, code) == ("unknown", 4)


# ---- r15 pass 16 A1 and A3 (adversary a83b407f; both introduced=true) ----
# DEFECT_CLASS (A1): a present-but-invalid value (null, absent, not a string) read as ABSENT, so the admission silently left the competitor set.
# DEFECT_CLASS (A3): a present-but-invalid number read as ABSENT, which gave the line loose bounds instead of making it unusable.

A1_STAGE = '{"at":"2026-11-28T12:01:00.0000000Z","event":"admit","ticket":"20261128T120000000Z-100-aabbcc","class":"exclusive-short","waitedMs":60000,"settleMs":0}'
A1_NULL_CLASS = '{"at":"2026-11-28T12:00:30.0000000Z","event":"admit","ticket":"20261128T115500000Z-300-aabbcc","class":null,"waitedMs":330000,"settleMs":0}'
A1_VALID_RIVAL = R12_R


@needs_pwsh
def test_r15_pass16_a1_the_adversary_ledger_with_a_null_class_admit_is_unknown_never_ahead(tmp_path) -> None:
    # The adversary's literal input: the stage, a root admit whose class is JSON null, then the valid shared rival.
    verdict, code, fields = _run(tmp_path, [A1_STAGE, A1_NULL_CLASS, A1_VALID_RIVAL], R12_S_ID, enqueue=False)
    assert (verdict, code) == ("unknown", 4), fields
    assert fields["reason"] == "admit-line-2-class-missing", fields


@needs_pwsh
@pytest.mark.parametrize("field,value,reason", [
    ("class", None, "class-missing"), ("class", 5, "class-not-a-string"), ("class", {"a": 1}, "class-not-a-string"), ("class", True, "class-not-a-string"),
    ("ticket", None, "ticket-missing"), ("ticket", 7, "ticket-not-a-string"), ("ticket", False, "ticket-not-a-string"),
], ids=lambda v: str(v))
def test_r15_pass16_a1_a_root_admit_with_a_null_or_non_string_ticket_or_class_is_unknown(tmp_path, field, value, reason) -> None:
    bad = json.loads(A1_NULL_CLASS)
    bad[field] = value
    verdict, code, fields = _run(tmp_path, [A1_STAGE, json.dumps(bad, separators=(",", ":")), A1_VALID_RIVAL], R12_S_ID, enqueue=False)
    assert (verdict, code) == ("unknown", 4), fields
    assert fields["reason"] == "admit-line-2-" + reason, fields


@needs_pwsh
@pytest.mark.parametrize("field", ["class", "ticket"])
def test_r15_pass16_a1_sibling_an_admit_with_the_field_absent_is_unknown(tmp_path, field) -> None:
    bad = json.loads(A1_NULL_CLASS)
    del bad[field]
    verdict, code, fields = _run(tmp_path, [A1_STAGE, json.dumps(bad, separators=(",", ":")), A1_VALID_RIVAL], R12_S_ID, enqueue=False)
    assert (verdict, code) == ("unknown", 4), fields
    assert fields["reason"] == "admit-line-2-%s-missing" % field, fields


# ---- r15 pass 17 A1 (adversary 4f857894): a BLANK string is as unattributable as a null; A3: an exact literal below zero or above the cap ----

@needs_pwsh
@pytest.mark.parametrize("field,value", [("class", ""), ("class", " "), ("class", "\t"), ("ticket", ""), ("ticket", " ")],
                         ids=["class-empty", "class-space", "class-tab", "ticket-empty", "ticket-space"])
def test_r15_pass17_a1_a_blank_ticket_or_class_on_a_root_admit_is_unknown_never_ahead(tmp_path, field, value) -> None:
    bad = json.loads(A1_NULL_CLASS)
    bad[field] = value
    if field == "ticket":
        bad["class"] = "shared"  # the adversary's sibling: blank ticket with class shared
    verdict, code, fields = _run(tmp_path, [A1_STAGE, json.dumps(bad, separators=(",", ":")), A1_VALID_RIVAL], R12_S_ID, enqueue=False)
    assert (verdict, code) == ("unknown", 4), fields
    assert fields["reason"] == "admit-line-2-%s-blank" % field, fields


@needs_pwsh
@pytest.mark.parametrize("which", ["stage-waited", "stage-settle", "rival-waited"])
def test_r15_pass17_a3_a_literal_that_is_below_zero_but_rounds_to_negative_zero_is_unusable(tmp_path, which) -> None:
    # The adversary's literal input: waitedMs -1e-400 (a double reads it as -0.0, which is >= 0); sibling settleMs; and the rival's own line.
    if which == "stage-waited":
        lines = [A1_STAGE.replace('"waitedMs":60000', '"waitedMs":-1e-400'), R12_R]
    elif which == "stage-settle":
        lines = [A1_STAGE.replace('"settleMs":0', '"settleMs":-1e-400'), R12_R]
    else:
        lines = [A1_STAGE, R12_R.replace('"waitedMs":900000', '"waitedMs":-1e-400')]
    verdict, code, fields = _run(tmp_path, lines, R12_S_ID)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "contradictory-timing")


@needs_pwsh
def test_r15_pass17_a3_control_an_exact_zero_written_as_negative_zero_is_usable(tmp_path) -> None:
    assert _run(tmp_path, [A1_STAGE.replace('"settleMs":0', '"settleMs":-0.0'), R12_R], R12_S_ID)[:2] == ("ahead", 0)


@needs_pwsh
def test_r15_pass16_a1_control_a_non_admit_line_with_a_null_class_is_still_ignored(tmp_path) -> None:
    exit_line = A1_NULL_CLASS.replace('"event":"admit"', '"event":"exit"')
    assert _run(tmp_path, [A1_STAGE, exit_line, A1_VALID_RIVAL], R12_S_ID)[:2] == ("ahead", 0)


@needs_pwsh
@pytest.mark.parametrize("which", ["stage", "rival"])
def test_r15_pass16_a3_the_adversary_unusable_number_is_unknown_never_ahead(tmp_path, which) -> None:
    # The adversary's literal input: waitedMs is 1e100 on the stage's line (or, symmetrically, on the rival's), the other line is valid.
    if which == "stage":
        lines = [A1_STAGE.replace('"waitedMs":60000', '"waitedMs":1e100'), R12_R]
    else:
        lines = [A1_STAGE, R12_R.replace('"waitedMs":900000', '"waitedMs":1e100')]
    verdict, code, fields = _run(tmp_path, lines, R12_S_ID)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "contradictory-timing")


# Differential: a present waitedMs/settleMs is usable iff it is a JSON number with 0 <= value <= 31 days; the stage's own bounds then need
# waitedMs + settleMs <= (at - enq) + 1 s tolerance and settleMs <= the same. EXACT oracle: fractions.Fraction over the literal's decimal text.
_FIXED_LITERALS = ["0", "1", "60000", "61000", "61001", "60999.5", "2678400000", "2678400001", "-1", "-0.5", "1e100", "1E5", "6.1e4", "6.1001e4",
                   "-1e-400", "-0.0", "-0", "0.0e5", "2678400000.000000001", "2678399999.99999999999", "5e-1000", "-5e-1000", "1e5000", '"5"', '"abc"', '"1e100"', "null", "true", "false", "[5]", "{}", '""']
# r16 (B1): exponents beyond +/-100000, where the r15 shortcut decided before it looked at the digits. Each is compensated or not by its digit count.
R16_BIG_OVER = "1" + "0" * 100011 + "e-100001"          # exactly 1e10: over the cap (r15 read it as 0)
R16_BIG_IN = "0." + "0" * 100001 + "1e100001"           # exactly 0.1: in range (r15 read it as bad)
R16_OPUS_MIRROR = "0." + "0" * 200000 + "1e100001"      # exactly 1e-100000: in range
_FIXED_LITERALS += [R16_BIG_OVER, R16_BIG_IN, R16_OPUS_MIRROR, "1e100001", "1e-100001", "-1e-100001", "0e100001", "0e-100001",
                    "9" * 100000 + "e-99991", "9" * 100000 + "e-99990", "6" + "0" * 100004 + "e-100000", "6" + "0" * 100004 + "e-100001"]
_RANDOM_LITERALS = [str(n) for n in random.Random(15).sample(range(0, 130000), 14)]


def _lit_id(lit: str) -> str:
    return lit if len(lit) <= 40 else "%s..len%d..%s" % (lit[:8], len(lit), lit[-10:])


def _exact(lit: str):
    # The literal's exact value, or None when it is no JSON number. Decimal -> Fraction is exact and never converts a long digit string to an
    # int through str (Python's int_max_str_digits limit would refuse a 100012-digit numerator and make the oracle lie).
    if not re.fullmatch(r"-?\d+(\.\d+)?([eE][+-]?\d+)?", lit):
        return None
    return Fraction(Decimal(lit))


def _oracle_unknown(w_lit: str, s_lit: str) -> bool:
    nums = []
    for lit in (w_lit, s_lit):
        v = _exact(lit)
        if v is None or v < 0 or v > 2678400000:
            return True  # present but unusable: the line is unusable
        nums.append(v)
    w, s = nums
    return (w + s > 61000) or (s > 61000)  # stage: enq 12:00:00, at 12:01:00; crossing beyond the 1 s tolerance is contradictory


@needs_pwsh
@pytest.mark.parametrize("field", ["waitedMs", "settleMs"])
@pytest.mark.parametrize("lit", _FIXED_LITERALS + _RANDOM_LITERALS, ids=_lit_id)
def test_r15_pass16_a3_differential_a_present_timing_field_is_usable_exactly_when_the_oracle_says_so(tmp_path, field, lit) -> None:
    w, s = ("60000", lit) if field == "settleMs" else (lit, "0")
    stage = '{"at":"2026-11-28T12:01:00.0000000Z","event":"admit","ticket":"%s","class":"exclusive-short","waitedMs":%s,"settleMs":%s}' % (R12_S_ID, w, s)
    verdict, code, fields = _run(tmp_path, [stage, R12_R], R12_S_ID)
    if _oracle_unknown(w, s):
        assert (verdict, code, fields["reason"]) == ("unknown", 4, "contradictory-timing"), (lit, field, fields)
    else:
        assert (verdict, code) == ("ahead", 0), (lit, field, fields)


# ---- r16 F1 (opus/sol B1, INV-9; pass 18 A1): the range is judged on the literal's effective magnitude ----
# DEFECT_CLASS: an exactness shortcut that concludes from the exponent alone, before the digits it scales are counted.

R16_STAGE_OVER_SETTLE = R12_S.replace('"settleMs":0', '"settleMs":' + R16_BIG_OVER)
R16_STAGE_OVER_WAITED = R12_S.replace('"waitedMs":60000', '"waitedMs":' + R16_BIG_OVER)


@needs_pwsh
@pytest.mark.parametrize("stage_line", [R16_STAGE_OVER_SETTLE, R16_STAGE_OVER_WAITED], ids=["settleMs", "waitedMs"])
def test_r16_f1_a_huge_mantissa_with_an_exponent_below_minus_100000_is_over_the_cap_never_zero(tmp_path, stage_line) -> None:
    # The opus/sol literal input: '1' + 100011 zeros + 'e-100001' is exactly 1e10 ms; r15 read it as 0 and printed ahead.
    verdict, code, fields = _run(tmp_path, [stage_line, R12_R], R12_S_ID)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "contradictory-timing"), fields


@needs_pwsh
@pytest.mark.parametrize("stage_line", [R12_S.replace('"settleMs":0', '"settleMs":' + R16_BIG_IN),
                                        R12_S.replace('"waitedMs":60000', '"waitedMs":' + R16_BIG_IN)], ids=["settleMs", "waitedMs"])
def test_r16_f1_mirror_a_compensated_huge_positive_exponent_in_range_is_usable(tmp_path, stage_line) -> None:
    # '0.' + 100001 zeros + '1e100001' is exactly 0.1 ms; r15 read it as bad (contradictory-timing, a wrong record).
    assert _run(tmp_path, [stage_line, R12_R], R12_S_ID)[:2] == ("ahead", 0)


# Range differential: a stage alone whose id is 32 days before its admit, so ANY in-range wait is consistent with its bounds. The verdict is
# ORDER_UNOBSERVED exactly when the Fraction oracle puts the literal in 0 .. 2678400000, and contradictory-timing otherwise. This reaches the
# m = 10 boundary (values near the cap), which the ahead differential above cannot see (any value over 61000 crosses its bounds there).
_R16_RANGE_LITERALS = _FIXED_LITERALS + [
    "2678400000" + "0" * 100001 + "e-100001", "2678400000" + "0" * 100000 + "1e-100001",       # the cap exactly / the cap plus 1e-100001
    "0." + "0" * 100005 + "26784e100015", "0." + "0" * 100005 + "26785e100015",               # the cap exactly / over it
    "0." + "0" * 100005 + "267839999999e100015", "0." + "0" * 100005 + "2678400000000001e100015",  # under it / just over it
    "26783999999e-1", "2678399999.9", "1" + "0" * 9, "99999" + "e5", "1" + "0" * 10, "3e9", "2.6784e9", "2.67840000001e9",
]
R16_OLD_STAGE_ID = "20261027T120000000Z-100-aabbcc"   # 32 days and 1 minute before the admit at 2026-11-28T12:01Z


@needs_pwsh
@pytest.mark.parametrize("field", ["waitedMs", "settleMs"])
@pytest.mark.parametrize("lit", _R16_RANGE_LITERALS, ids=_lit_id)
def test_r16_f1_range_differential_a_timing_literal_is_in_range_exactly_when_the_oracle_says_so(tmp_path, field, lit) -> None:
    w, s = (lit, "0") if field == "waitedMs" else ("0", lit)
    stage = '{"at":"2026-11-28T12:01:00.0000000Z","event":"admit","ticket":"%s","class":"exclusive-short","waitedMs":%s,"settleMs":%s}' % (R16_OLD_STAGE_ID, w, s)
    verdict, code, fields = _run(tmp_path, [stage], R16_OLD_STAGE_ID)
    v = _exact(lit)
    if v is None or v < 0 or v > 2678400000:
        assert (verdict, code, fields["reason"]) == ("unknown", 4, "contradictory-timing"), (_lit_id(lit), field, fields)
    else:
        assert (verdict, code) == ("ORDER_UNOBSERVED", 3), (_lit_id(lit), field, fields)


# ---- r16 F2 (opus B2; sol INV-10; pass 18 A2): a class read as heavy-slot reads it, and no admit line dropped unread ----
# DEFECT_CLASS: a filter that drops a line it does not recognise (ordinal class, Bad not enforced) instead of failing closed.

R16_SHARED_FIRST = '{"at":"2026-11-28T12:00:30.0000000Z","event":"admit","ticket":"20261128T115000000Z-300-aabbcc","class":"Shared","waitedMs":600000,"settleMs":0}'
R16_SHARED_ID = "20261128T115000000Z-300-aabbcc"


def _three_receipts(tmp_path: Path) -> None:
    (tmp_path / "receipts").mkdir(exist_ok=True)
    for t in (R12_S_ID, R12_R_ID, R16_SHARED_ID, "20261128T115500000Z-300-aabbcc", "20261128T121000000Z-300-aabbcc"):
        (tmp_path / "receipts" / f"{t}.json").write_text('{"ticket":"%s",%s}' % (t, R12_BODY), encoding="utf-8")


@needs_pwsh
@pytest.mark.parametrize("klass", ["Shared", "SHARED", "sHaReD"])
def test_r16_f2_the_opus_repro_a_shared_ticket_logged_in_another_case_is_a_competitor(tmp_path, klass) -> None:
    # Opus's three lines: an older young `Shared` ticket admitted before the stage, the stage, then the ordinary shared rival. As `shared` it is
    # unordered (unknown/4); r15 dropped `Shared` from the competitor set and printed ahead/0.
    # ENQUEUE-BOUNDS-1: a shared admission appended BEFORE the stage's admit acquired first and is no competitor under the event contract, so
    # the row now appends the `Shared` line AFTER the stage (at 12:05, as its control does) with no enqueue event of its own: counted as a
    # competitor it reads unknown competitor-enqueue-event-missing; dropped (r15's defect) the rival R12_R would witness ahead/0.
    _three_receipts(tmp_path)
    later = R16_SHARED_FIRST.replace('"class":"Shared"', '"class":"%s"' % klass).replace("12:00:30.0000000Z", "12:05:00.0000000Z")
    verdict, code, fields = _run(tmp_path, [_enq(R12_R_ID), _enq(R12_S_ID), R12_S, R12_R, later], R12_S_ID, receipts=False)
    assert (verdict, code) == ("unknown", 4), fields
    assert fields["reason"] == "competitor-enqueue-event-missing", fields


@needs_pwsh
@pytest.mark.parametrize("klass", ["shared", "Shared", "SHARED", "sHaReD"])
def test_r16_f2_the_literal_opus_lines_read_the_same_in_every_case_under_the_event_contract(tmp_path, klass) -> None:
    # ENQUEUE-BOUNDS-1 contract change: Opus's literal three lines (with enqueue events in id order). The first shared ticket's admit precedes
    # the stage's, so it acquired first and was not passed; the rival R12_R, enqueued before the stage and admitted after it, is the witness.
    # The verdict must not depend on the letter case the first line's class was logged in.
    _three_receipts(tmp_path)
    first = R16_SHARED_FIRST.replace('"class":"Shared"', '"class":"%s"' % klass)
    verdict, code, fields = _run(tmp_path, [first, R12_S, R12_R], R12_S_ID, receipts=False)
    assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, "1"), fields


@needs_pwsh
def test_r16_f2_control_the_same_ticket_logged_as_shared_reads_the_same(tmp_path) -> None:
    _three_receipts(tmp_path)
    later = R16_SHARED_FIRST.replace('"class":"Shared"', '"class":"shared"').replace("12:00:30.0000000Z", "12:05:00.0000000Z")
    verdict, code, fields = _run(tmp_path, [_enq(R12_R_ID), _enq(R12_S_ID), R12_S, R12_R, later], R12_S_ID, receipts=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "competitor-enqueue-event-missing"), fields


@needs_pwsh
def test_r16_f2_a_shared_witness_logged_as_shared_in_capitals_still_proves_ahead(tmp_path) -> None:
    # The witness side: the only older rival is logged `SHARED`. r15 dropped it, so the stage read ORDER_UNOBSERVED with a real witness present.
    assert _run(tmp_path, [R12_S, R12_R.replace('"class":"shared"', '"class":"SHARED"')], R12_S_ID)[:2] == ("ahead", 0)


@needs_pwsh
@pytest.mark.parametrize("klass", ["banana", "sha­red", "ſhared", "shared​", "exclusive_short", "shared-", "share d"],
                         ids=["banana", "soft-hyphen", "long-s", "zero-width-space", "underscore", "trailing-hyphen", "inner-space"])
def test_r16_f2_a_line_that_is_not_the_stage_with_no_heavy_slot_class_is_unknown_never_dropped(tmp_path, klass) -> None:
    # heavy-slot logs only shared, exclusive-short or exclusive (in the case it was given); any other class on a line that is not the stage's
    # is an admission nobody can classify. r15 dropped it (not 'shared' ordinally) and the ordinary rival after it printed ahead/0.
    _three_receipts(tmp_path)
    first = _tamper_raw(R16_SHARED_FIRST, **{"class": klass})
    verdict, code, fields = _run(tmp_path, [first, R12_S, R12_R], R12_S_ID, receipts=False, enqueue=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "admit-line-1-class-unrecognised"), fields


@needs_pwsh
@pytest.mark.parametrize("klass", ["exclusive", "Exclusive", "exclusive-short", "EXCLUSIVE-SHORT"])
def test_r16_f2_control_a_valid_exclusive_line_is_recognised_and_is_no_competitor(tmp_path, klass) -> None:
    _three_receipts(tmp_path)
    first = _tamper_raw(R16_SHARED_FIRST, **{"class": klass})
    assert _run(tmp_path, [first, R12_S, R12_R], R12_S_ID, receipts=False)[:2] == ("ahead", 0)


@needs_pwsh
@pytest.mark.parametrize("event", ["Admit", "ADMIT"])
def test_r16_f2_sweep_an_admit_event_in_another_case_is_unknown_never_skipped(tmp_path, event) -> None:
    # Sibling of the class compare: heavy-slot writes the event as the literal 'admit'. r15 skipped an `Admit` line, so the older shared ticket
    # admitted first (which makes the verdict unknown when read) vanished and the rival printed ahead/0.
    _three_receipts(tmp_path)
    first = R16_SHARED_FIRST.replace('"class":"Shared"', '"class":"shared"').replace('"event":"admit"', '"event":"%s"' % event)
    verdict, code, fields = _run(tmp_path, [first, R12_S, R12_R], R12_S_ID, receipts=False, enqueue=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "ledger-line-1-event-not-exact"), fields


R16_SOL_INV10 = '{"at":"2026-11-28T12:00:30.0000000Z","event":"admit","ticket":"20261128T115500000Z-300-aabbcc","class":"exclusive-short","waitedMs":-1,"settleMs":0}'


@needs_pwsh
@pytest.mark.parametrize("line", [
    R16_SOL_INV10,
    R16_SOL_INV10.replace('"class":"exclusive-short"', '"class":"exclusive"'),
    R16_SOL_INV10.replace('"waitedMs":-1', '"waitedMs":0').replace('"settleMs":0', '"settleMs":1e100'),
    R16_SOL_INV10.replace("20261128T115500000Z", "20261128T100000000Z"),                     # an old line (2 h before the stage's admit)
    R16_SOL_INV10.replace("20261128T115500000Z-300-aabbcc", "not-a-heavy-slot-id"),          # no usable id
    R16_SOL_INV10.replace('"at":"2026-11-28T12:00:30.0000000Z"', '"at":"2026-11-28T10:00:30"').replace("20261128T115500000Z", "20261128T100000000Z"),  # an old line with no usable stamp (a young one is unusable-stamp already)
    R16_SOL_INV10.replace("20261128T115500000Z", "20261128T121000000Z").replace('"waitedMs":-1', '"waitedMs":0'),  # at before its own id
    R16_SOL_INV10.replace('"class":"exclusive-short"', '"class":"shared"').replace("20261128T115500000Z", "20261128T100000000Z"),  # old shared
], ids=["sol-inv10-exclusive-short", "exclusive", "settle-1e100", "old-line", "no-heavy-slot-id", "no-zone-stamp", "at-before-id", "old-shared"])
def test_r16_f2_sol_inv10_a_bad_line_that_is_not_the_stage_makes_the_proof_unknown_never_ahead(tmp_path, line) -> None:
    # Sol's literal input (prepended to the ordinary stage and rival): a non-target exclusive-short admission with waitedMs -1 was marked Bad
    # and then dropped by the shared-only rival filter, so ahead/0 stood. Every sibling filter (class, age, id, stamp) is a row.
    _three_receipts(tmp_path)
    verdict, code, fields = _run(tmp_path, [line, R12_S, R12_R], R12_S_ID, receipts=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "contradictory-timing"), fields


@needs_pwsh
def test_r16_f2_control_a_valid_exclusive_short_line_that_is_not_the_stage_still_reads_ahead(tmp_path) -> None:
    _three_receipts(tmp_path)
    good = R16_SOL_INV10.replace('"waitedMs":-1', '"waitedMs":330000')
    assert _run(tmp_path, [good, R12_S, R12_R], R12_S_ID, receipts=False)[:2] == ("ahead", 0)


# ---- r16 pass 19 A1 (adversary 46d9865e, introduced major): chronology is judged over EVERY line the verdict reads, not only rival vs stage ----
# DEFECT_CLASS: a pairwise check applied to one pair (stage, rival) where the promise covers every pair the verdict reads.

R16_P19_R2 = '{"at":"2026-11-28T12:04:00.0000000Z","event":"admit","ticket":"20261128T115500000Z-300-aabbcc","class":"shared","waitedMs":540000,"settleMs":0}'


@needs_pwsh
def test_r16_pass19_a1_two_rivals_whose_stamps_contradict_their_append_order_are_unknown_never_ahead(tmp_path) -> None:
    # The adversary's literal input: stage, rival at 12:05, then a second rival appended later but stamped 12:04 (a 60 s reversal between rivals).
    # Each rival agrees with the stage, so r16's first head printed ahead older_shared_queued=2.
    _three_receipts(tmp_path)
    verdict, code, fields = _run(tmp_path, [R12_S, R12_R, R16_P19_R2], R12_S_ID, receipts=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "contradictory-chronology"), fields


@needs_pwsh
@pytest.mark.parametrize("lines", [
    [R16_SHARED_FIRST.replace('"class":"Shared"', '"class":"shared"').replace('"at":"2026-11-28T12:00:30', '"at":"2026-11-28T12:00:50'),
     R16_SHARED_FIRST.replace('"class":"Shared"', '"class":"shared"').replace("115000000Z-300", "115500000Z-300").replace('"waitedMs":600000', '"waitedMs":300000'),
     R12_S, R12_R],
], ids=["two-rivals-before-the-stage-reversed"])
def test_r16_pass19_a1_sibling_a_reversal_between_rivals_admitted_before_the_stage_is_unknown(tmp_path, lines) -> None:
    # Both rivals precede the stage and each agrees with it (12:00:50, then 12:00:30, both before 12:01), but they disagree with each other.
    _three_receipts(tmp_path)
    verdict, code, fields = _run(tmp_path, lines, R12_S_ID, receipts=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "contradictory-chronology"), fields


@needs_pwsh
def test_r16_pass19_a1_control_two_rivals_in_stamp_order_still_read_ahead(tmp_path) -> None:
    _three_receipts(tmp_path)
    in_order = R16_P19_R2.replace('"at":"2026-11-28T12:04:00', '"at":"2026-11-28T12:06:00').replace('"waitedMs":540000', '"waitedMs":660000')
    verdict, code, fields = _run(tmp_path, [R12_S, R12_R, in_order], R12_S_ID, receipts=False)
    assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, "2"), fields


# ---- r17 F1 (adversary pass 20 A1; sol/fable/opus-key3 r16 CR): every stamped admit line in the span the verdict reads is walked ----
# DEFECT_CLASS: a line filter (shared, young, heavy-slot id) applied BEFORE a chronology judgement, so a clock step on a line the filter drops
# goes unseen. The span is the stage's and its rivals' first to last line; lines outside it are not walked (a whole-ledger walk would let one
# historical step poison every later proof, fable r16).

R17_MID_ID = "20261128T115500000Z-300-aabbcc"
R17_MID = '{"at":"2026-11-28T12:00:30.0000000Z","event":"admit","ticket":"%s","class":"exclusive","waitedMs":60000,"settleMs":0}' % R17_MID_ID
R17_OLD_SHARED_ID = "20261128T105500000Z-300-aabbcc"   # 66 min before the stage's 12:01 admit: not a rival


def _r17_mid(at: str = "12:00:30", klass: str = "exclusive", ticket: str = R17_MID_ID) -> str:
    return (R17_MID.replace('"at":"2026-11-28T12:00:30', '"at":"2026-11-28T%s' % at)
            .replace('"class":"exclusive"', '"class":"%s"' % klass).replace(R17_MID_ID, ticket))


def _r17_receipts(tmp_path: Path) -> None:
    _three_receipts(tmp_path)
    for t in (R17_OLD_SHARED_ID,):
        (tmp_path / "receipts" / f"{t}.json").write_text('{"ticket":"%s",%s}' % (t, R12_BODY), encoding="utf-8")


@needs_pwsh
@pytest.mark.parametrize("middle", [
    _r17_mid(),                                                    # fable's table row 7: stage 12:01, exclusive 12:00:30, shared 12:05
    _r17_mid(klass="exclusive-short"),
    _r17_mid(klass="shared", ticket=R17_OLD_SHARED_ID),            # an old shared middle (id 10:55), outside the rival filter by age
    _r17_mid(klass="EXCLUSIVE"),
    _r17_mid(ticket="not-a-heavy-slot-id"),                        # no heavy-slot id: it never reached the admit list at all
], ids=["exclusive", "exclusive-short", "old-shared", "exclusive-capitals", "no-heavy-slot-id"])
def test_r17_f1_a_clock_step_on_an_in_span_line_that_is_not_read_is_unknown_never_ahead(tmp_path, middle) -> None:
    # The adversary's literal ledger: the middle line passes every per-line check, is no rival, and was never walked, so cb872b09 printed ahead/0.
    _r17_receipts(tmp_path)
    verdict, code, fields = _run(tmp_path, [R12_S, middle, R12_R], R12_S_ID, receipts=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "contradictory-chronology"), fields


@needs_pwsh
@pytest.mark.parametrize("middle", [
    _r17_mid(ticket=R17_OLD_SHARED_ID, klass="shared").replace('"at":"2026-11-28T12:00:30.0000000Z"', '"at":"2026-11-28T12:00:30"'),   # no zone
    _r17_mid(ticket=R17_OLD_SHARED_ID, klass="shared").replace('"at":"2026-11-28T12:00:30.0000000Z"', '"at":["2026-11-28T12:02:00Z"]'),
    _r17_mid(ticket="not-a-heavy-slot-id").replace('"at":"2026-11-28T12:00:30.0000000Z"', '"at":"soon"'),
    _r17_mid(ticket="not-a-heavy-slot-id").replace('"at":"2026-11-28T12:00:30.0000000Z",', ''),                                      # no `at`
], ids=["old-no-zone", "old-array", "no-id-garbage", "no-id-absent"])
def test_r17_f1_an_in_span_admit_line_with_an_unusable_at_is_unknown(tmp_path, middle) -> None:
    # A line inside the span whose `at` cannot be read cannot be shown to be in order (a young one was unusable-stamp already, r12 pass 14 A1).
    _r17_receipts(tmp_path)
    verdict, code, fields = _run(tmp_path, [R12_S, middle, R12_R], R12_S_ID, receipts=False, enqueue=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "admit-line-2-unusable-stamp"), fields


@needs_pwsh
@pytest.mark.parametrize("lines", [
    [_r17_mid(at="12:00:50"), _r17_mid(at="12:00:20", ticket="20261128T115400000Z-301-aabbcc"), R12_S, R12_R],   # a step before the span
    [R12_S, R12_R, _r17_mid(at="12:00:00")],                                                                       # a step after the span
    [_r17_mid(at="12:00:30").replace('"at":"2026-11-28T12:00:30.0000000Z"', '"at":"2026-11-28T12:00:30"').replace(R17_MID_ID, R17_OLD_SHARED_ID), R12_S, R12_R],  # old unusable `at` before it
    [R12_S, _r17_mid(at="12:02:00"), R12_R],                                                                       # an in-span line in order
], ids=["step-before-span", "step-after-span", "unusable-at-before-span", "in-span-in-order"])
def test_r17_f1_control_a_step_outside_the_span_or_an_in_order_middle_keeps_the_old_verdict(tmp_path, lines) -> None:
    _r17_receipts(tmp_path)
    verdict, code, fields = _run(tmp_path, lines, R12_S_ID, receipts=False)
    assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, "1"), fields


@needs_pwsh
@pytest.mark.parametrize("klass", ["exclusive", "exclusive-short", "old-shared"])
@pytest.mark.parametrize("pos", [0, 1, 2])
@pytest.mark.parametrize("at", ["12:00:00", "12:03:00", "12:10:00"])
def test_r17_f1_property_the_verdict_matches_an_exact_span_oracle_for_every_placement(tmp_path, klass, pos, at) -> None:
    # Property row: one extra admit line X at every position around the stage S (12:01) and rival R (12:05), at three stamps. Oracle, exact:
    # X is walked iff it sits between S and R (pos 1), and the verdict is contradictory-chronology iff the stamps S, X, R then go back somewhere.
    ticket = R17_OLD_SHARED_ID if klass == "old-shared" else R17_MID_ID
    x = _r17_mid(at=at, klass="shared" if klass == "old-shared" else klass, ticket=ticket)
    lines = [R12_S, R12_R]
    lines.insert(pos, x)
    stamps = {"S": "12:01:00", "X": at, "R": "12:05:00"}
    # ENQUEUE-BOUNDS-1 r2 (adversary A1): the span also covers every candidate the event verdict reads, so an old shared X appended after R
    # (pos 2) is walked as well.
    span = ["S", "X", "R"] if pos == 1 else (["S", "R", "X"] if klass == "old-shared" and pos == 2 else ["S", "R"])
    reversed_in_span = any(stamps[a] > stamps[b] for a, b in zip(span, span[1:]))
    _r17_receipts(tmp_path)
    verdict, code, fields = _run(tmp_path, lines, R12_S_ID, receipts=False)
    # ENQUEUE-BOUNDS-1: an old shared X appended after S (pos 1 or 2) enqueued first (fixture id order) and acquired after S: a second witness.
    witnesses = "2" if klass == "old-shared" and pos >= 1 else "1"
    if reversed_in_span:
        assert (verdict, code, fields["reason"]) == ("unknown", 4, "contradictory-chronology"), (lines, fields)
    else:
        assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, witnesses), (lines, fields)


def _write_empty(tmp_path: Path) -> Path:
    path = tmp_path / "empty.jsonl"
    path.write_text("", encoding="utf-8")
    return path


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
def test_r9_the_sites_name_the_ticket_line_and_no_longer_claim_an_id_stamp_orders_tickets(site) -> None:
    # G5/G6 (Grok, r9): the id for -TicketId comes from the guard's BUILD_HEAVY_SLOT_TICKET stdout line, and "ahead" is not read from an id stamp.
    text = re.sub(r"\s*\n#\s*", " ", SITES[site].read_text(encoding="utf-8")) if site != "doctrine_note" else SITES[site].read_text(encoding="utf-8")
    assert "BUILD_HEAVY_SLOT_TICKET ticket=<id> class=<class>" in text, site
    assert not re.search(r"still queued at its admit time", text), f"{site} still says ahead is judged by creation-time age"
    assert not re.search(r'line of the build.s heavy-slot log', text), f"{site} still sends the reader to the heavy-slot log for the id"
    assert re.search(r"append(ed)? order", text) and re.search(r"\bunknown\b", text), f"{site} does not name append order and unknown"


@pytest.mark.parametrize("site", ["build_guard", "doctrine_note"])
def test_the_admit_line_is_named_the_ask_and_the_wait_never_the_proof_of_order(site) -> None:
    text = SITES[site].read_text(encoding="utf-8")
    assert not re.search(r"admit line[^.]{0,80}(stays the proof|is the proof|proves the order)", text), site
    assert "ORDER_UNOBSERVED" in text and "heavy-slot-order-proof.ps1" in text, site
    assert re.search(r"waitedMs", text) and re.search(r"not (the )?order", text), site


# ---- HEAVY-SLOT-ORDER-PROOF-ENQUEUE-BOUNDS-1: precedence from the ledger's enqueue/admit EVENTS in append order, never from a clock ----
# Inputs: #931 adversary pass 9 A1-A3 (lane-VENUE-STAGE-...-r8-20261128T1825Z/adversary-c914a560.json) and pass 12 A1
# (lane-VENUE-STAGE-...-r10-20261128T2040Z/adversary-9ee63617.json). Each `_literal` row feeds the adversary's ledger verbatim (no enqueue line,
# as heavy-slot writes it today); each `_schedule` row adds the enqueue events the adversary's stated schedule implies, in that order.

EB_S = "20261128T120000000Z-100-aabbcc"
EB_R = "20261128T115000000Z-200-aabbcc"
P12_S = '{"at":"2026-11-28T12:00:01.0000000Z","event":"admit","ticket":"20261128T120000000Z-100-aabbcc","class":"exclusive-short","waitedMs":1000,"settleMs":0,"samples":1}'
P12_R_ID = "20261128T115950000Z-200-aabbcc"
P12_R = '{"at":"2026-11-28T12:00:04.0000000Z","event":"admit","ticket":"20261128T115950000Z-200-aabbcc","class":"shared","waitedMs":6000,"settleMs":0,"samples":1}'
P9A1_S = '{"at":"2026-11-28T12:01:00.0000000Z","event":"admit","ticket":"20261128T120000000Z-100-aabbcc","class":"exclusive-short"}'
P9A1_R = '{"at":"2026-11-28T12:05:00.0000000Z","event":"admit","ticket":"20261128T115000000Z-200-aabbcc","class":"shared"}'
P9A2_R = '{"at":"2026-11-28T12:00:30.0000000Z","event":"admit","ticket":"20261128T115000000Z-200-aabbcc","class":"shared"}'
P9A2_S = '{"at":"2026-11-28T12:03:00.0000000Z","event":"admit","ticket":"20261128T120000000Z-100-aabbcc","class":"exclusive-short"}'
P9A3_R = '{"at":"2026-11-28T12:02:00.0000000Z","event":"admit","ticket":"20261128T115000000Z-200-aabbcc","class":"shared"}'
P9A3_S = '{"at":"2026-11-28T12:01:00.0000000Z","event":"admit","ticket":"20261128T120000000Z-100-aabbcc","class":"exclusive-short"}'


@needs_pwsh
def test_enqueue_bounds_pass9_a1_literal_an_id_stamp_is_no_enqueue_event_so_the_verdict_is_unknown(tmp_path) -> None:
    verdict, code, fields = _run(tmp_path, [P9A1_S, P9A1_R], EB_S, enqueue=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "stage-enqueue-event-missing"), fields


@needs_pwsh
def test_enqueue_bounds_pass9_a1_schedule_a_rival_enqueued_after_the_stage_admit_is_not_jumped(tmp_path) -> None:
    # Schedule: the stage enqueues 12:00 and admits 12:01; the shared ticket (id minted 11:50) enqueues 12:02 and admits 12:05.
    lines = [_enq(EB_S, "2026-11-28T12:00:00.0000000Z"), P9A1_S, _enq(EB_R, "2026-11-28T12:02:00.0000000Z"), P9A1_R]
    verdict, code, fields = _run(tmp_path, lines, EB_S)
    assert (verdict, code, fields["older_shared_queued"]) == ("ORDER_UNOBSERVED", 3, "0"), fields


@needs_pwsh
def test_enqueue_bounds_pass9_a1_schedule_the_same_admits_after_an_earlier_rival_enqueue_are_ahead(tmp_path) -> None:
    # The same two admit lines with no timing field: the events alone order them, so the old "unordered" unknown becomes the exact ahead.
    lines = [_enq(EB_R), _enq(EB_S), P9A1_S, P9A1_R]
    verdict, code, fields = _run(tmp_path, lines, EB_S)
    assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, "1"), fields


@needs_pwsh
def test_enqueue_bounds_pass9_a2_literal_a_holder_admitted_before_the_stage_is_no_jump(tmp_path) -> None:
    verdict, code, fields = _run(tmp_path, [P9A2_R, P9A2_S], EB_S, enqueue=False)
    assert (verdict, code, fields["older_shared_queued"]) == ("ORDER_UNOBSERVED", 3, "0"), fields


@needs_pwsh
def test_enqueue_bounds_pass9_a2_schedule_the_stage_enqueued_while_the_holder_settled(tmp_path) -> None:
    # Schedule: shared enqueued, acquired 11:59:50, settled to 12:00:30; the stage enqueued at 12:00 (before the holder's admit line).
    lines = [_enq(EB_R), _enq(EB_S, "2026-11-28T12:00:00.0000000Z"), P9A2_R, P9A2_S]
    verdict, code, fields = _run(tmp_path, lines, EB_S)
    assert (verdict, code, fields["older_shared_queued"]) == ("ORDER_UNOBSERVED", 3, "0"), fields


@needs_pwsh
@pytest.mark.parametrize("lines, reason", [
    ([R12_S, _enq(R12_S_ID), _enq(R12_R_ID), R12_R], "stage-enqueue-after-admit"),
    ([_enq(R12_S_ID), R12_S, R12_R, _enq(R12_R_ID)], "competitor-enqueue-after-admit"),
], ids=["stage-enqueue-after-its-admit", "rival-enqueue-after-its-admit"])
def test_enqueue_bounds_pass9_a3_contradictory_event_chronology_is_unknown_never_ahead(tmp_path, lines, reason) -> None:
    # A3's class on the event clock: clocks that would read ahead (R12_S/R12_R) do not outvote an event order that cannot have happened.
    verdict, code, fields = _run(tmp_path, lines, R12_S_ID)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, reason), fields


@needs_pwsh
def test_enqueue_bounds_pass9_a3_control_the_literal_clock_step_stays_unknown(tmp_path) -> None:
    # Control (also unknown at the base): the pass 9 A3 ledger, with or without enqueue events, never reads ahead.
    for lines in ([P9A3_R, P9A3_S], [_enq(EB_R), _enq(EB_S), P9A3_R, P9A3_S]):
        verdict, code, fields = _run(tmp_path, lines, EB_S, enqueue=False)
        assert (verdict, code, fields["reason"]) == ("unknown", 4, "contradictory-chronology"), fields


@needs_pwsh
def test_enqueue_bounds_pass12_a1_literal_the_bounds_false_ahead_is_unknown(tmp_path) -> None:
    verdict, code, fields = _run(tmp_path, [P12_S, P12_R], EB_S, enqueue=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "stage-enqueue-event-missing"), fields


@needs_pwsh
def test_enqueue_bounds_pass12_a1_schedule_a_rival_enqueued_after_the_stage_admit_is_never_ahead(tmp_path) -> None:
    # Schedule: stage enqueues 12:00:00, admits 12:00:01; shared (id minted 11:59:50) enqueues 12:00:02; the wall clock steps back 4 s before
    # its admit line (12:00:04). Its waitedMs bounds said "older"; the events say it enqueued after the stage was admitted.
    lines = [_enq(EB_S, "2026-11-28T12:00:00.0000000Z"), P12_S, _enq(P12_R_ID, "2026-11-28T12:00:02.0000000Z"), P12_R]
    verdict, code, fields = _run(tmp_path, lines, EB_S)
    assert (verdict, code, fields["older_shared_queued"]) == ("ORDER_UNOBSERVED", 3, "0"), fields


@needs_pwsh
def test_enqueue_bounds_control_the_pass12_admits_after_an_earlier_rival_enqueue_are_ahead(tmp_path) -> None:
    verdict, code, fields = _run(tmp_path, [_enq(P12_R_ID), _enq(EB_S), P12_S, P12_R], EB_S)
    assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, "1"), fields


@needs_pwsh
def test_enqueue_bounds_an_id_stamp_never_decides_the_order(tmp_path) -> None:
    # The rival's id (12:00:30) is YOUNGER than the stage's, but its enqueue event is first: ahead. The base read the id and said not older.
    young_r = "20261128T120030000Z-200-aabbcc"
    r_line = '{"at":"2026-11-28T12:05:00.0000000Z","event":"admit","ticket":"%s","class":"shared","waitedMs":1000,"settleMs":0}' % young_r
    verdict, code, fields = _run(tmp_path, [_enq(young_r), _enq(R12_S_ID), R12_S, r_line], R12_S_ID)
    assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, "1"), fields


@needs_pwsh
@pytest.mark.parametrize("lines, reason", [
    ([_enq(R12_S_ID), R12_S, R12_R], "competitor-enqueue-event-missing"),
    ([R12_S, R12_R], "stage-enqueue-event-missing"),
    ([_enq(R12_R_ID), _enq(R12_S_ID), _enq(R12_S_ID), R12_S, R12_R], "duplicate-enqueue-line-for-ticket"),
    ([_enq(R12_R_ID), _enq(R12_R_ID), _enq(R12_S_ID), R12_S, R12_R], "duplicate-enqueue-line-for-competitor"),
], ids=["rival-enqueue-missing", "stage-enqueue-missing", "stage-enqueue-twice", "rival-enqueue-twice"])
def test_enqueue_bounds_missing_or_duplicate_enqueue_events_are_unknown_never_ahead(tmp_path, lines, reason) -> None:
    verdict, code, fields = _run(tmp_path, lines, R12_S_ID, enqueue=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, reason), fields


@needs_pwsh
@pytest.mark.parametrize("bad, reason", [
    (_enq(R12_R_ID).replace('"event":"enqueue"', '"event":"Enqueue"'), "ledger-line-1-event-not-exact"),
    (_enq(R12_R_ID).replace('"ticket":"%s"' % R12_R_ID, '"ticket":["%s"]' % R12_R_ID), "enqueue-line-1-ticket-not-a-string"),
    (_enq(R12_R_ID).replace('"ticket":"%s"' % R12_R_ID, '"ticket":" "'), "enqueue-line-1-ticket-blank"),
    (_enq(R12_R_ID).replace('"ticket":"%s",' % R12_R_ID, ''), "enqueue-line-1-ticket-missing"),
], ids=["event-case", "ticket-array", "ticket-blank", "ticket-absent"])
def test_enqueue_bounds_an_enqueue_line_nobody_can_attribute_is_unknown(tmp_path, bad, reason) -> None:
    verdict, code, fields = _run(tmp_path, [bad, _enq(R12_R_ID), _enq(R12_S_ID), R12_S, R12_R], R12_S_ID, enqueue=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, reason), fields


# ---- r2 adversary pass on c24c1ba0 (review-adversary-HEAVY-SLOT-ORDER-PROOF-ENQUEUE-BOUNDS-1-r2-c24c1ba0): A1-A4 introduced, A6 advisory ----
EB2_OLD_R = "20261128T105500000Z-200-aabbcc"   # 66 min before the stage's admit: the age filter keeps it out of the rivals


@needs_pwsh
@pytest.mark.parametrize("rival, reason", [
    ('{"at":"2026-11-28T12:00:59.0000000Z","event":"admit","ticket":"%s","class":"shared","waitedMs":0,"settleMs":0}' % EB2_OLD_R,
     "contradictory-chronology"),
    ('{"event":"admit","ticket":"%s","class":"shared","waitedMs":0,"settleMs":0}' % EB2_OLD_R, "admit-line-4-unusable-stamp"),
], ids=["clock-step-back", "at-absent"])
def test_r2_a1_the_chronology_walk_covers_a_candidate_the_age_filter_skips(tmp_path, rival, reason) -> None:
    # A1: the event verdict reads a candidate of any age, so the clock-step veto must read it too (c24c1ba0 printed ahead/0).
    lines = [_enq(EB2_OLD_R), _enq(R12_S_ID), R12_S, rival]
    verdict, code, fields = _run(tmp_path, lines, R12_S_ID, enqueue=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, reason), fields


@needs_pwsh
def test_r2_a1_control_the_same_old_candidate_in_clock_order_is_still_ahead(tmp_path) -> None:
    rival = '{"at":"2026-11-28T12:01:05.0000000Z","event":"admit","ticket":"%s","class":"shared","waitedMs":0,"settleMs":0}' % EB2_OLD_R
    verdict, code, fields = _run(tmp_path, [_enq(EB2_OLD_R), _enq(R12_S_ID), R12_S, rival], R12_S_ID, enqueue=False)
    assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, "1"), fields


EB2_Q = "20261128T120040000Z-100-aabbcc"


@needs_pwsh
def test_r2_a2_a_witness_reaped_from_the_queue_before_its_admit_is_unknown_never_ahead(tmp_path) -> None:
    # A2, literal: R's queue file was reaped before the stage Q was admitted; its heartbeat restored it later, so its enqueue line no longer
    # shows it was queued when Q was admitted (c24c1ba0 printed ahead/0).
    lines = [_enq(EB2_OLD_R, "2026-11-28T11:59:55.0000000Z"), _enq(EB2_Q, "2026-11-28T12:00:40.0000000Z"),
             '{"at":"2026-11-28T12:00:40.0000000Z","event":"reaped","kind":"queue","ticket":"%s","pid":200}' % EB2_OLD_R,
             '{"at":"2026-11-28T12:01:00.0000000Z","event":"admit","ticket":"%s","class":"exclusive-short","waitedMs":200,"settleMs":0}' % EB2_Q,
             '{"at":"2026-11-28T12:01:05.0000000Z","event":"admit","ticket":"%s","class":"shared","waitedMs":68000,"settleMs":0}' % EB2_OLD_R]
    verdict, code, fields = _run(tmp_path, lines, EB2_Q, enqueue=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "competitor-queue-event-between-enqueue-and-admit"), fields


@needs_pwsh
def test_r2_a2_sibling_a_stage_reaped_between_its_enqueue_and_admit_is_unknown(tmp_path) -> None:
    reaped = '{"at":"2026-11-28T12:00:30.0000000Z","event":"reaped","kind":"queue","ticket":"%s","pid":100}' % R12_S_ID
    verdict, code, fields = _run(tmp_path, [_enq(R12_R_ID), _enq(R12_S_ID), reaped, R12_S, R12_R], R12_S_ID, enqueue=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "stage-queue-event-between-enqueue-and-admit"), fields


@needs_pwsh
def test_r2_a2_control_an_event_after_the_witness_admit_leaves_ahead(tmp_path) -> None:
    exit_line = '{"at":"2026-11-28T12:06:00.0000000Z","event":"exit","ticket":"%s","code":0}' % R12_R_ID
    verdict, code, fields = _run(tmp_path, [_enq(R12_R_ID), _enq(R12_S_ID), R12_S, R12_R, exit_line], R12_S_ID, enqueue=False)
    assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, "1"), fields


def _domain_receipts(name: str) -> dict:
    return {t: json.dumps({"ticket": t, "slotName": name, "slotCount": 1, "slots": [0], "hostId": "HOST-A"}) for t in (R12_S_ID, R12_R_ID)}


EB2_A3_LINES = [_enq(R12_R_ID), _enq(R12_S_ID),
                '{"at":"2026-11-28T12:00:01.0000000Z","event":"admit","ticket":"%s","class":"exclusive-short","waitedMs":100,"settleMs":0}' % R12_S_ID,
                '{"at":"2026-11-28T12:00:02.0000000Z","event":"admit","ticket":"%s","class":"shared","waitedMs":50,"settleMs":0}' % R12_R_ID]


@needs_pwsh
@pytest.mark.parametrize("name", ["Local\\Proof", "Proof", "global\\Proof"], ids=["local", "unprefixed", "lowercase-global"])
def test_r2_a3_a_slot_name_that_is_not_one_machine_wide_mutex_is_unknown(tmp_path, name) -> None:
    # A3: two sessions with HEAVY_SLOT_NAME=Local\Proof hold two mutexes with equal receipt text (c24c1ba0 printed ahead/0).
    verdict, code, fields = _run(tmp_path, EB2_A3_LINES, R12_S_ID, enqueue=False, receipt_text=_domain_receipts(name))
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "slot-domain-not-global"), fields


@needs_pwsh
def test_r2_a3_control_the_same_ledger_in_a_global_domain_is_ahead(tmp_path) -> None:
    verdict, code, fields = _run(tmp_path, EB2_A3_LINES, R12_S_ID, enqueue=False, receipt_text=_domain_receipts("Global\\Proof"))
    assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, "1"), fields


@needs_pwsh
def test_r2_a4_a_ledger_line_that_names_a_root_member_twice_is_unknown(tmp_path) -> None:
    # A4, literal: ConvertFrom-Json kept the last "event" and read an exit line as R's enqueue (c24c1ba0 printed ahead/0).
    first = '{"event":"exit","event":"enqueue","ticket":"%s"}' % R12_R_ID
    rival = R12_R.replace(',"waitedMs":900000,"settleMs":0', '')
    verdict, code, fields = _run(tmp_path, [first, _enq(R12_S_ID), R12_S, rival], R12_S_ID, enqueue=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "ledger-line-1-duplicate-key"), fields


@needs_pwsh
def test_r2_a4_sibling_a_receipt_that_names_a_member_twice_is_unknown(tmp_path) -> None:
    text = {R12_R_ID: '{"ticket":"%s","slotName":"Local\\\\X","slotName":"Global\\\\MLV-HeavySlot","slotCount":1}' % R12_R_ID}
    verdict, code, fields = _run(tmp_path, [_enq(R12_R_ID), _enq(R12_S_ID), R12_S, R12_R], R12_S_ID, enqueue=False, receipt_text=text)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "receipt-duplicate-key"), fields


@needs_pwsh
@pytest.mark.parametrize("first, reason", [
    ('{"event":"exit","event":"enqueue","ticket":"%s",}' % R12_R_ID, "ledger-line-1-not-strict-json"),
    ('{"event":"enqueue","ticket":"%s","x":%s1%s}' % (R12_R_ID, "[" * 65, "]" * 65), "ledger-line-1-not-strict-json"),
], ids=["trailing-comma-duplicate", "nested-65"])
def test_r2_pass2_a1_a_line_only_the_lenient_parser_accepts_is_unknown(tmp_path, first, reason) -> None:
    # Pass 2 A1 (908df685): ConvertFrom-Json accepts a trailing comma and deep nesting; the strict parser refused them, the duplicate guard read
    # that as "no duplicate", and the last `event` supplied a witness (ahead/0).
    rival = R12_R.replace(',"waitedMs":900000,"settleMs":0', '')
    verdict, code, fields = _run(tmp_path, [first, _enq(R12_S_ID), R12_S, rival], R12_S_ID, enqueue=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, reason), fields


@needs_pwsh
def test_r2_pass2_a1_sibling_a_receipt_only_the_lenient_parser_accepts_is_unknown(tmp_path) -> None:
    text = {R12_R_ID: '{"ticket":"%s","slotName":"Local\\\\X","slotName":"Global\\\\MLV-HeavySlot","slotCount":1,}' % R12_R_ID}
    verdict, code, fields = _run(tmp_path, [_enq(R12_R_ID), _enq(R12_S_ID), R12_S, R12_R], R12_S_ID, enqueue=False, receipt_text=text)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "receipt-not-strict-json"), fields


@needs_pwsh
@pytest.mark.parametrize("who, reason", [(R12_R_ID, "competitor-reaped-after-enqueue"), (R12_S_ID, "stage-reaped-after-enqueue")],
                         ids=["witness", "stage"])
def test_r2_pass2_a2_a_reap_logged_after_the_admit_is_still_a_reap(tmp_path, who, reason) -> None:
    # Pass 2 A2 (908df685): the reap of R's queue file is logged at 12:05:01, after R's admit, so the between-check never saw it (ahead/0).
    late = '{"at":"2026-11-28T12:05:01.0000000Z","event":"reaped","kind":"queue","ticket":"%s","pid":200}' % who
    verdict, code, fields = _run(tmp_path, [_enq(R12_R_ID), _enq(R12_S_ID), R12_S, R12_R, late], R12_S_ID, enqueue=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, reason), fields


@needs_pwsh
def test_r2_a6_a_receipt_that_does_not_parse_is_unknown_even_with_a_held_record(tmp_path) -> None:
    # A6 (advisory, in scope): the broken receipt was skipped and the held record supplied the domain (ahead/0 on base and c24c1ba0).
    (tmp_path / "held").mkdir()
    (tmp_path / "held" / f"{R12_R_ID}.json").write_text(json.dumps({"ticket": R12_R_ID, "slotName": "Global\\MLV-HeavySlot", "slotCount": 1}),
                                                       encoding="utf-8")
    text = {R12_R_ID: "{broken"}
    verdict, code, fields = _run(tmp_path, [_enq(R12_R_ID), _enq(R12_S_ID), R12_S, R12_R], R12_S_ID, enqueue=False, receipt_text=text)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "receipt-not-one-object"), fields


# ---- r3/r4: pass 2 A3 (introduced blocker on 908df685) ----
# DEFECT_CLASS: contract gap -- two receipts with equal slotName/slotCount text were read as one mutex; no machine identity was in the evidence.
# Two hosts that share one state directory can both genuinely report Global\HeavySlot x1 while holding two different mutexes, so equal receipt
# text proves nothing about acquire order. The receipt (or held record) must name a stable `hostId` (a non-blank string; the producer card
# HEAVY-SLOT-LEDGER-ENQUEUE-EVENT-1 writes it, for example the MachineGuid), and the stage's and every witness's must be ordinal-equal.

A3_ABSENT = object()  # the receipt has no hostId member at all
A3_LINES = [_enq(R12_R_ID), _enq(R12_S_ID), R12_S, R12_R]


def _host_receipts(host_s, host_r) -> dict:
    out = {}
    for t, h in ((R12_S_ID, host_s), (R12_R_ID, host_r)):
        body = {"ticket": t, "slotName": "Global\\HeavySlot", "slotCount": 1, "slots": [0]}
        if h is not A3_ABSENT:
            body["hostId"] = h
        out[t] = json.dumps(body)
    return out


@needs_pwsh
def test_r4_a3_literal_two_hosts_with_equal_receipt_text_are_unknown(tmp_path) -> None:
    # The adversary's input: both receipts genuinely say Global\HeavySlot x1 but come from two machines (R acquired on B first, S on A).
    verdict, code, fields = _run(tmp_path, A3_LINES, R12_S_ID, enqueue=False, receipt_text=_host_receipts("HOST-A", "HOST-B"))
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "slot-domain-host-mismatch"), fields


@needs_pwsh
def test_r4_a3_control_the_same_host_on_both_receipts_is_ahead(tmp_path) -> None:
    verdict, code, fields = _run(tmp_path, A3_LINES, R12_S_ID, enqueue=False, receipt_text=_host_receipts("HOST-A", "HOST-A"))
    assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, "1"), fields


@needs_pwsh
@pytest.mark.parametrize("bad", [A3_ABSENT, None, 7, True, "", " ", "\t\n", ["HOST-A"], {"id": "HOST-A"}],
                         ids=["absent", "null", "number", "bool", "empty", "space", "tab-newline", "array", "object"])
@pytest.mark.parametrize("where", ["stage", "witness"])
def test_r4_a3_a_missing_or_unusable_host_id_on_the_stage_or_a_witness_is_unknown(tmp_path, bad, where) -> None:
    hosts = ("HOST-A", "HOST-A")
    hosts = (bad, hosts[1]) if where == "stage" else (hosts[0], bad)
    verdict, code, fields = _run(tmp_path, A3_LINES, R12_S_ID, enqueue=False, receipt_text=_host_receipts(*hosts))
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "slot-domain-host-missing"), fields


@needs_pwsh
def test_r4_a3_a_held_only_witness_record_on_another_host_is_unknown(tmp_path) -> None:
    # The witness is still running: its held record (no receipt yet) is the evidence, and it names another host.
    (tmp_path / "receipts").mkdir()
    (tmp_path / "held").mkdir()
    (tmp_path / "receipts" / f"{R12_S_ID}.json").write_text(_host_receipts("HOST-A", "HOST-A")[R12_S_ID], encoding="utf-8")
    (tmp_path / "held" / f"{R12_R_ID}.json").write_text(_host_receipts("HOST-A", "HOST-B")[R12_R_ID], encoding="utf-8")
    verdict, code, fields = _run(tmp_path, A3_LINES, R12_S_ID, enqueue=False, receipts=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "slot-domain-host-mismatch"), fields


@needs_pwsh
def test_r4_a3_control_a_held_only_witness_record_on_the_same_host_is_ahead(tmp_path) -> None:
    (tmp_path / "receipts").mkdir()
    (tmp_path / "held").mkdir()
    (tmp_path / "receipts" / f"{R12_S_ID}.json").write_text(_host_receipts("HOST-A", "HOST-A")[R12_S_ID], encoding="utf-8")
    (tmp_path / "held" / f"{R12_R_ID}.json").write_text(_host_receipts("HOST-A", "HOST-A")[R12_R_ID], encoding="utf-8")
    verdict, code, fields = _run(tmp_path, A3_LINES, R12_S_ID, enqueue=False, receipts=False)
    assert (verdict, code, fields["older_shared_queued"]) == ("ahead", 0, "1"), fields


@needs_pwsh
def test_r4_a3_the_host_id_comes_from_the_same_record_that_names_the_domain(tmp_path) -> None:
    # A receipt that names the domain but no host is not completed from the held record beside it.
    (tmp_path / "receipts").mkdir()
    (tmp_path / "held").mkdir()
    (tmp_path / "receipts" / f"{R12_S_ID}.json").write_text(_host_receipts("HOST-A", "HOST-A")[R12_S_ID], encoding="utf-8")
    (tmp_path / "receipts" / f"{R12_R_ID}.json").write_text(_host_receipts("HOST-A", A3_ABSENT)[R12_R_ID], encoding="utf-8")
    (tmp_path / "held" / f"{R12_R_ID}.json").write_text(_host_receipts("HOST-A", "HOST-A")[R12_R_ID], encoding="utf-8")
    verdict, code, fields = _run(tmp_path, A3_LINES, R12_S_ID, enqueue=False, receipts=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "slot-domain-host-missing"), fields


A3_HOST_POOL = ["HOST-A", "host-a", "HOST-A ", "HOST­A", "HOST-B", "", "  ", "Hé", "Hé"]


@needs_pwsh
@pytest.mark.parametrize("hs, hr", [(a, b) for a in A3_HOST_POOL for b in A3_HOST_POOL if (A3_HOST_POOL.index(a) + 2 * A3_HOST_POOL.index(b)) % 3 == 0])
def test_r4_a3_oracle_ahead_iff_both_host_ids_are_non_blank_and_ordinal_equal(tmp_path, hs, hr) -> None:
    # Oracle: a pair is a proof only when both are non-blank strings that are the same code units (case, trailing space, U+00AD and a
    # decomposed accent all differ). A blank on either side is `missing` (the stage is read first); otherwise unequal is `mismatch`.
    verdict, code, fields = _run(tmp_path, A3_LINES, R12_S_ID, enqueue=False, receipt_text=_host_receipts(hs, hr))
    if not hs.strip() or not hr.strip():
        want = ("unknown", 4, "slot-domain-host-missing")
    elif hs != hr:
        want = ("unknown", 4, "slot-domain-host-mismatch")
    else:
        want = ("ahead", 0, "admitted-before-a-shared-ticket-whose-enqueue-event-precedes-the-stage-enqueue")
    assert (verdict, code, fields["reason"]) == want, (hs, hr, fields)


# ---- r3/r4: pass 2 A2, the part no reader can see (DISTINGUISH A2) ----
# DEFECT_CLASS: contract gap -- a queue-state change the ledger never logs is invisible to a reader that reads only the ledger.
# A reap whose ledger append failed AND whose restore wrote no enqueue line cannot be told from a ticket that sat in the queue throughout; only
# producer contract item 2 (HEAVY-SLOT-LEDGER-ENQUEUE-EVENT-1) closes it. What the reader DOES see is a restored queue file: the producer writes a
# new enqueue line for it, and two enqueue lines for one competitor read unknown wherever they sit. These rows pin that (controls: they pass
# on a76e8c74 and must keep passing).


@needs_pwsh
@pytest.mark.parametrize("lines", [
    [_enq(R12_R_ID), _enq(R12_S_ID), R12_S, _enq(R12_R_ID), R12_R],
    [_enq(R12_R_ID), _enq(R12_S_ID), _enq(R12_R_ID), R12_S, R12_R],
    [_enq(R12_R_ID), _enq(R12_S_ID), R12_S, R12_R, _enq(R12_R_ID)],
], ids=["restored-after-stage-admit", "restored-before-stage-admit", "restored-after-witness-admit"])
def test_r4_a2_control_a_restored_queue_file_logs_a_second_enqueue_line_and_is_unknown(tmp_path, lines) -> None:
    verdict, code, fields = _run(tmp_path, lines, R12_S_ID, enqueue=False)
    assert (verdict, code, fields["reason"]) == ("unknown", 4, "duplicate-enqueue-line-for-competitor"), fields
