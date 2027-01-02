"""Render docs/roadmap.md from the board's card-queue.json.

The roadmap used to mirror the frozen dual-lane queue.json, 14 of whose 16 rows have
landed, so it read as drained while the live dispatch surface held dozens of open cards.
card-queue.json (schema mlv-app/card-queue/v1) is the live surface: this renders its open
`product`/`playback` rows and the rate at which they are landing versus arriving.

The card-queue file is board-local (gitignored) and absent from hosted CI, so the path is
a required argument. The output is a pure function of that file: no wall clock, the
7-day window is anchored on its `generated_utc`, so `--check` is stable.

Landing time of a merged row is its `merged_utc` when the row carries one. Without it,
the landing time is the newest of `source_ledger_stamp`, `pinned_utc` and every
`declared@<utc>` in `evidence`, which is the last time the hub touched the row. Declaration
and pin stamps are not merge events, so that fallback is an approximation (a lower bound
on the real merge time), not a measurement. Intake time is `source_ledger_stamp`.

Scope rulings (for example a deferral) are data, not code: an optional top-level `scope_notes`
list of `{"title": ..., "text": ...}` in card-queue.json is rendered as `**title.** text` under
the open table and under "Parked with reason". This file holds no PR number or card id; a queue
without `scope_notes` renders no note. The hub owns the block and removes a note when it lapses.

Owner asks (OWNER-ASK-PARK-GUARD-1): a row with `origin` of `owner` is counted whatever its
`kind` (an owner ask filed as unclassified or hub-tooling used to vanish from this file). On
the open table its kind cell reads `<kind> (owner)` when the kind is not product or playback.
Parked owner asks get their own `## Parked owner asks` section, longest-parked first, with the
park reason and the age in whole days from the park stamp (`pinned_utc` when present, else
`source_ledger_stamp`) to `generated_utc`; they are not repeated under "Parked with reason".
At most OWNER_LIST_MAX (25) are listed, then one `- ... and N more owner asks parked` line, and
the open table lists at most 25 owner asks of another kind the same way, so docs/roadmap.md
stays inside its 20000-byte budget however many owner asks the board holds.
Deny by default (r2): a parked owner ask is OWED unless its row carries a structured
`resolution` (one of done, duplicate, superseded, no_go, refused), which only
`Update-CardQueue.ps1 -Set <CARD> -State parked -Resolution <r>` writes. The park note is
never read for that: free text that says "shipped" or "DONE" is still owed. A resolved owner
ask of product or playback kind is listed under "Parked with reason" with its resolution; one
of another kind is tooling churn and is counted on a single line there. Any other
`resolution` value is bad input (exit 2).

Usage:
    py -3 tools/coordination/render_roadmap.py --card-queue <card-queue.json> --out docs/roadmap.md
    py -3 tools/coordination/render_roadmap.py --card-queue <card-queue.json> --out docs/roadmap.md --check
    py -3 tools/coordination/render_roadmap.py --card-queue <card-queue.json> --drain-line

Exit: 0 ok / written, 1 `--check` and the file differs (or is missing), 2 bad input.
Bad input includes a malformed stamp (`generated_utc`, `source_ledger_stamp`, `pinned_utc`,
`merged_utc`, a `declared@` token in `evidence`) or a malformed `order_chain`; the message
names the file, the row index and the field. A `declared@` token is malformed unless it is
exactly `declared@YYYY-MM-DDTHH:MM:SSZ` (trailing `.,;:)]}'"` is ignored): a non-zero-padded
stamp would otherwise lose or win the string `max()` that picks the landing day.
r2: a stamp is checked whole, not by its date prefix (an impossible clock, an offset past 23:59,
more than 100 fractional digits, or a UTC day outside 0001-01-01..9999-12-31 exits 2), and a
card id or kind that is not a short pipe-free token, or a card that is not a string, exits 2.
r3: a stamp holds no whitespace except the one T-or-space date/time separator; any string anywhere in the queue (keys included)
that is not UTF-8 text (a lone surrogate) exits 2; and when the owner lists at cap 0 still leave the file over 20000 bytes, all
owner output collapses to one line no longer than the "(no owner ask is parked)" placeholder, so owner asks add zero bytes
(a closed owner ask is then left out of the drain counts too; an open one of product/playback kind is a product row and stays).
r3 pass 7: `state`, `order_chain.chain` and `order_chain.predecessor` must each fit one table cell (a string of at most 120
printable characters with no pipe), a scope note is one printable line, and rows that tie on every sort key are ordered by
their canonical JSON, so the output never depends on the input row order.
ROADMAP-RENDER-PARKED-BUDGET-1: when every tier above is still over 20000 bytes (and the base renders: a board it cannot render is still
refused, exit 2), the last tier shrinks only "Parked with reason", on the collapsed text and on its lean variant (UTC days, the base's
shorter header, no owner section; with an owner row a header no larger that points at card-queue.json): parked notes take the longest fitting
length on a ladder of PARKED_NOTE_STEP (10) characters from NOTE_MAX down to none, then parked lines are capped behind one
`- ... and N more parked (card-queue.json)` line. The layout keeping the most lines, then the longest notes, wins. Line sizes are summed,
not re-rendered, so the tier costs O(n). When no form fits, the smallest is written. Open rows, the drain section and scope notes are never cut.
r3 (pass 7 A1): within one render() each note is normalised once, each stamp read as a UTC day once and each row serialised once, and owner
caps at or above the longest owner list (which all render the OWNER_LIST_MAX text) are skipped: 22000 parked 5400-char notes, 22 s -> 1.3 s.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
import calendar
import contextvars
import threading
from datetime import date, datetime, timedelta
from fractions import Fraction   # exact instants: a rational number has no precision context to round in
import math
from pathlib import Path

SCHEMA = "mlv-app/card-queue/v1"
KINDS = ("product", "playback")
CLOSED_STATES = ("merged", "parked")
WINDOW_DAYS = 7
NOTE_MAX = 140
REQUIRED = ("card", "kind", "priority", "state", "source_ledger_stamp")
DECLARED_RX = re.compile(r"declared@(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ)")
# Every declared@ token, however it is spelled; validation compares it to DECLARED_RX.
DECLARED_TOKEN_RX = re.compile(r"declared@(\S*)")
TOKEN_TRAILING_PUNCT = ".,;:)]}'\""

# What this file's freshness really rests on (ROADMAP-RENDER-CHECK-CI-1): no caller runs `--check`, so the header must not say the hub does.
# It is exactly as many budget bytes as the header it replaced (970): a longer header moves every board's tier boundary, and a board
# pushed from an owner-aware tier into the bare one is read by textual day instead of UTC day (adversary r2 A2). The stale "whose 16 rows
# had mostly landed" history sentence is what paid for the longer freshness text.
# What the drift detector (board-local roadmap-tracked-drift.ps1) really compares: card names, priorities and the WORDS of the scope notes above
# the open table (whitespace-normalised). Not the parked notes, not state or kind, not the generated stamp or the Drain section (r3 sol D-06).
# It also reads every table row's priority as an integer and throws on anything else, which files nothing (verdict=unknown): the capped owner
# summary row ("-" priority, the "... and N more" row emitted near line 474), an empty state, a boolean or out-of-Int64 priority. The header says "or none if a row will not
# parse" for that (r4 sol + opus blocker). Even a readable drift files only when no card was filed in the last 7 days, none exists for the
# day, and its state file and the ledger read: so the header says "may file", never "files" (r5 sol adversary A1). The parse mismatch itself is the detector's, board-local and outside this PR (OPEN, see the PR comment).
HEADER = """\
# MLV-App product roadmap

Rendered by `tools/coordination/render_roadmap.py` from the board's `card-queue.json`.
That file sits under `.claude-state/hub-autopilot/`,
gitignored, absent from hosted checkouts, so this is the only place a reviewer
without local state sees the open backlog. If they differ, `card-queue.json`
wins: re-render, do not edit by hand. The hub renders a copy to
`.claude-state/heartbeat/roadmap-live.md` every hour. When this file is
7 or more days old and its open cards, priorities or pre-table note words differ from the queue,
a drift detector may file a refresh card, or none if a row will not parse. `--check` is manual; no CI runs it.

Only rows with `kind` of `product` or `playback` are shown, plus owner asks
(`origin` = `owner`) of any kind. Hub-tooling, factory, hygiene and ci-flake cards are
tooling churn, not counted. Unclassified rows are not counted, even if
the card name says PLAYBACK, unless the owner asked.
"""
# The bare (last) render tier is master's file for every board without a resolved owner park (a resolved one is labelled with its
# resolution, or left out, in _render_base; tied rows are ordered), so it carries master's header: the longer HEADER above would
# push a board that fit the budget on master over it (r4 blocker). Master's one false sentence ("The hub checks freshness with `--check`.",
# 40 bytes) is replaced by a true one of the SAME 40 bytes, so every board's byte count in this tier is still exactly master's.
HEADER_BASE = """\
# MLV-App product roadmap

Rendered by `tools/coordination/render_roadmap.py` from the board's `card-queue.json`
(schema `mlv-app/card-queue/v1`), the live dispatch surface. It replaces the earlier
mirror of the frozen dual-lane `queue.json`, whose 16 rows had mostly landed. The
card-queue file lives under `.claude-state/hub-autopilot/`, which is gitignored and absent
from every hosted checkout, so this file is the only place a reviewer without local state
can see the open product backlog. Where the two disagree, `card-queue.json` wins:
re-render, do not edit by hand. `--check` is manual; no hub job runs it.

Only rows with `kind` of `product` or `playback` are shown. Hub-tooling, factory,
hygiene and ci-flake cards are tooling churn and are not counted here. Rows the board has
not classified are not counted either, even when the card name says PLAYBACK.
"""
# (ROADMAP-RENDER-PARKED-BUDGET-1 r2, pass 5 A1) the lean layout of a board with any owner row: no owner section (51 bytes on a board that fit
# without the row), but the same header with its last sentences swapped for a pointer to card-queue.json. It is no larger than HEADER_BASE
# (test-pinned), so in that layout an owner ask adds zero bytes, as OWNER_COLLAPSED_LINE adds none in the collapsed one.
HEADER_LEAN_OWNER = HEADER_BASE.replace(
    "hygiene and ci-flake cards are tooling churn and are not counted here. Rows the board has\n"
    "not classified are not counted either, even when the card name says PLAYBACK.\n",
    "hygiene, ci-flake and unclassified cards are not counted. Owner asks other than open\n"
    "product or playback cards are not listed here: `card-queue.json` holds them.\n")   # (pass 6 A2) an open product owner ask IS listed
OWNER = "owner"


def _counted(r: dict) -> bool:
    """A product/playback row, or an owner ask of any kind."""
    return r["kind"] in KINDS or r.get("origin") == OWNER


def _kind_cell(r: dict) -> str:
    return r["kind"] if r["kind"] in KINDS else "%s (owner)" % r["kind"]


def _parked_since(r: dict) -> str:
    return r.get("pinned_utc") or r["source_ledger_stamp"]


# Deny by default (OWNER-ASK-PARK-GUARD-1 r2, adversary A1 on 8ba4f8ab; fleet card
# mlv-app/spelling-chase-scanner-needs-a-deny-by-default-name, softwarefactory-fleet-doctrine specs/mlv-app/cards.md:663).
# r1 read the park NOTE for completion words and then chased each way prose can say "not yet": "after #123 has shipped",
# "hasn't shipped", "blocker #123 shipped; still waiting for #456", "not\nDONE". Every new rule leaked to a new
# spelling, which is the trap that card records. So the note is never read here. A parked owner ask is owed unless its
# row carries a structured `resolution` from the closed vocabulary below, and only the hub writes one, through
# Update-CardQueue.ps1 -Set <CARD> -State parked -Resolution <r> (a value outside the vocabulary exits 2 there and here).
# The price is over-reporting: a delivered ask stays on the owed list until the hub states its resolution once.
RESOLUTIONS = ("done", "duplicate", "superseded", "no_go", "refused")


def _resolution(r: dict) -> str:
    """The row's structured resolution, or '' when it has none (absent or null): that row is not closed."""
    return r.get("resolution") or ""


def _undelivered_owner_ask(r: dict) -> bool:
    """An owner ask still owed: origin owner and no resolution. Its notes are display text only."""
    return r.get("origin") == OWNER and not _resolution(r)


# At most this many owner asks are listed per section (longest-parked first for the parked ones, table order for the
# open ones); the rest are counted on one line. docs/roadmap.md has a 20000-byte budget (test_roadmap_queue_parity.py).
OWNER_LIST_MAX = 25
# (r2 pass-4 A2) render() shrinks every owner list (never a product row) one row at a time until the file fits this budget, so owner
# asks alone can never push docs/roadmap.md over it. It is the same number tools/repo_hygiene/test_roadmap_queue_parity.py holds the file to.
ROADMAP_BUDGET_BYTES = 20000
# (r2 pass-4 A3/A4) a card id and a kind land in a table cell and in sort keys: a pipe or a line break would split the row, a non-string
# cannot sort, and an unbounded length breaks the budget. Anything else is bad input (exit 2), not a render-time crash.
CARD_RX = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]{0,119}", re.ASCII)
KIND_RX = re.compile(r"[A-Za-z0-9][A-Za-z0-9 _.-]{0,39}", re.ASCII)
# (r2 pass-4 A1) a fraction is read exactly, so its length is bounded (int() refuses more than 4300 digits): longer is bad input.
FRACTION_MAX_DIGITS = 100


# (adversary pass 2 A3/A4/A6/A7) a stamp is read exactly: every fractional digit is kept, an explicit offset is applied, and the
# instant is a Fraction count of UTC seconds, so a 7-digit fraction, a -02:00 offset or a far-future year never truncates,
# rounds or overflows. A stamp in no such shape (date only, an odd tail) reads as that date's UTC midnight, as before.
# (r2 A2 on 8ba4f8ab) the fraction is digits / 10**len(digits), an exact rational: no arithmetic context caps the digits, so
# 2026-10-22T00:00:00.0000000000000000001Z is later than 00:00:00Z by exactly 1e-19 s and never rounds into the next whole second.
# (r3 A3 on 6c9167ce) no gap before the zone: the old `\s*` there let CR, TAB, VT, FF or a trailing space through, and a CR then reached the
# generated_from line raw. The one date/time separator (T or a single space) is the only whitespace a stamp may hold (_stamp_problem).
_STAMP_RX = re.compile(r"^(\d{4})-(\d\d)-(\d\d)[T ](\d\d):(\d\d)(?::(\d\d)(?:[.,](\d+))?)?(Z|[+-]\d\d:?\d\d)?$", re.IGNORECASE | re.ASCII)
_DATE_ONLY_RX = re.compile(r"[0-9]{4}-[0-9]{2}-[0-9]{2}", re.ASCII)


def _instant(stamp: str) -> Fraction:
    """Exact UTC seconds since the epoch, as a Fraction (every fractional digit kept)."""
    m = _STAMP_RX.fullmatch(stamp)   # (r3 A3 sibling) as written, like _stamp_problem: nothing stripped, no `$` before a final LF
    if not m:
        d = _day(stamp)
        return Fraction(calendar.timegm((d.year, d.month, d.day, 0, 0, 0)))
    y, mo, d, h, mi = (int(m.group(i)) for i in range(1, 6))
    secs = calendar.timegm((y, mo, d, h, mi, int(m.group(6) or 0)))
    tz = m.group(8)
    if tz and tz.upper() != "Z":
        sign = -1 if tz[0] == "-" else 1
        hh, mm = int(tz[1:3]), int(tz[-2:])
        secs -= sign * (hh * 3600 + mm * 60)
    digits = m.group(7) or ""
    return Fraction(secs) + (Fraction(int(digits), 10 ** len(digits)) if digits else Fraction(0))


class _Memo:
    """(ROADMAP-RENDER-PARKED-BUDGET-1 r5, sol r4 blocker) What one memo scope remembers: canonical row text by row identity, normalised
    notes and UTC days by content. One object per _in_memo_scope(), reachable only from that scope, so it dies with it: no call can read
    another call's entries (a row edited between two renders is read afresh) and no completed board outlives its own scope.
    (r6, sol r5 blockers) Two more rules. The note and day memos hold only an exact `str` as a key: an equal-valued subclass (its own split(),
    no hash) is read directly, as the uncached call reads it. And a closed memo is emptied and refuses new entries: a callback scheduled during
    a render copies the render's context, so the memo stays reachable after the scope; being empty and closed it keeps no board alive."""
    __slots__ = ("rows", "notes", "subnotes", "days", "open", "_lock")

    def __init__(self) -> None:
        self.rows: dict = {}    # {id(row): (row, canonical JSON)}: the row is kept, so a reused id() never returns another's text
        self.notes: dict = {}   # {raw note: normalised note}: exact `str` keys only
        # (r8, sol r7 A2) {id(note): (note, normalised note)} for a str SUBCLASS: it is read by its own split(), once per scope. The layout search
        # measures a note and the chosen layout is formatted later; a split() that answers differently per call made those two disagree (a text
        # that overflowed the budget was returned as the fitting one). The note is kept, so a reused id() never returns another's text.
        self.subnotes: dict = {}
        self.days: dict = {}    # {stamp: UTC day}: exact `str` keys only
        self.open = True
        self._lock = threading.Lock()

    # (r7, sol r6 blocker) Every store is a check-and-write under one lock, and close() takes the same lock: `is the scope open` is decided at the
    # moment of the write, never before the value was computed. A worker that copied the render's context and was still computing when the scope
    # ended finds the memo closed and stores nothing (r6 checked `open` first, computed, then wrote, so its value landed in the emptied memo).
    def put_row(self, r: dict, text: str) -> None:
        with self._lock:
            if self.open:
                self.rows[id(r)] = (r, text)

    def put_note(self, raw: str, text: str) -> None:
        with self._lock:
            if self.open:
                self.notes[raw] = text

    def put_subnote(self, raw: str, text: str) -> str:
        """Store-or-return: the first answer stored for this note object stands (a concurrent reader of the same note gets the same text)."""
        with self._lock:
            if not self.open:
                return text
            hit = self.subnotes.get(id(raw))
            if hit is not None and hit[0] is raw:
                return hit[1]
            self.subnotes[id(raw)] = (raw, text)
            return text

    def put_day(self, stamp: str, day: date) -> None:
        with self._lock:
            if self.open:
                self.days[stamp] = day

    def close(self) -> None:
        with self._lock:
            self.open = False
            self.rows.clear()
            self.notes.clear()
            self.subnotes.clear()
            self.days.clear()


def _live_memo() -> "_Memo | None":
    """The open scope's memo, else None: a memo whose scope has ended (reached through a context a callback captured) is never read or filled."""
    memo = _MEMO.get()
    return memo if memo is not None and memo.open else None


# The innermost open memo scope of this thread or task, else None (every memo function then computes directly). A ContextVar, not a module
# global: independent threads, tasks and nested scopes each see their own _Memo, so there is no shared depth count, no lock and nothing to clear.
_MEMO: contextvars.ContextVar = contextvars.ContextVar("render_roadmap_memo", default=None)


def _utc_day(stamp: str) -> date:
    """The UTC calendar day of a stamp (an offset can move it off the date its text starts with).
    (ROADMAP-RENDER-PARKED-BUDGET-1 r3, pass 7 A1 class sweep) memoised in the open scope: every owner cap re-read each open row's stamp
    as an exact instant (22000 open rows x 26 caps: 6.6 s)."""
    memo = _live_memo()
    if memo is None or type(stamp) is not str:   # (r6) a str subclass is read as itself: equal by value is not the same string
        return _utc_day_of(stamp)
    day = memo.days.get(stamp)
    if day is None:
        day = _utc_day_of(stamp)
        memo.put_day(stamp, day)
    return day


def _utc_day_of(stamp: str) -> date:
    whole = math.floor(_instant(stamp))   # exact floor of a rational: 23:59:59.999.. stays on its own day
    try:
        return date(1970, 1, 1) + timedelta(seconds=whole)
    except OverflowError:   # (r2 pass-4 A7) never a substitute day: _load already refused a stamp whose UTC day is out of range
        raise ValueError("stamp %r is outside the UTC date range 0001-01-01..9999-12-31" % stamp) from None


def _die(message: str) -> "None":
    print("render_roadmap: " + message, file=sys.stderr)
    raise SystemExit(2)


def _day(stamp: str) -> date:
    return datetime.strptime(stamp[:10], "%Y-%m-%d").date()


def _landed_stamp(r: dict) -> str:
    if r.get("merged_utc"):
        return r["merged_utc"]
    stamps = [r["source_ledger_stamp"]]
    if r.get("pinned_utc"):
        stamps.append(r["pinned_utc"])
    stamps += DECLARED_RX.findall(r.get("evidence") or "")
    return max(stamps, key=_instant)   # newest INSTANT: a string max picks the older of 08:00:00Z and 08:00:00.100Z


def _canonical(r: dict) -> str:
    """(r3 pass-7 A3) the row as canonical JSON: the last sort key, so rows that tie on every other key (a duplicate card id
    whose stamps name the same instant, e.g. 00:00:00Z and 01:00:00+01:00) render in one order whatever the input order.
    (ROADMAP-RENDER-PARKED-BUDGET-1 r3, pass 7 A1) While render() runs, each row is serialised once, not once per sort (5 sorts of every
    row: 110000 dumps of 5400-char rows on a 22000-row board). The memo keeps the row itself, so a reused id() never returns another's text."""
    memo = _live_memo()
    if memo is None:
        return json.dumps(r, sort_keys=True, ensure_ascii=True)
    hit = memo.rows.get(id(r))
    if hit is None or hit[0] is not r:
        text = json.dumps(r, sort_keys=True, ensure_ascii=True)
        memo.put_row(r, text)
        return text
    return hit[1]


def _sort_key(r: dict) -> tuple:
    return (r["priority"], _instant(r["source_ledger_stamp"]), r["card"], _canonical(r))


def _chain(r: dict) -> str:
    oc = r.get("order_chain")
    if not oc:
        return "-"
    pred = oc.get("predecessor")
    return "%s #%s %s" % (oc["chain"], oc["index"], "after " + pred if pred else "first")


def _scope_notes(data: dict) -> list:
    """Scope-note paragraphs (each followed by a blank line) from the queue's optional scope_notes block."""
    out = []
    for n in data.get("scope_notes") or []:
        out += ["**%s.** %s" % (n["title"], n["text"]), ""]
    return out


def _note_text(raw: str) -> str:
    """A park note with its whitespace normalised. (ROADMAP-RENDER-PARKED-BUDGET-1 r3, pass 7 A1) memoised in the open scope: every owner
    cap, layout and ladder probe re-split each raw note, 33 times per row, and 22000 5400-char notes took 20 s against the drift wrapper's
    12 s. The scope's memo dies with it, so it holds one board's notes at most."""
    memo = _live_memo()
    if memo is None:
        return _normalise_note(raw)
    if type(raw) is not str:   # (r6) a str subclass is read as itself: its own split(), and it may not be hashable
        hit = memo.subnotes.get(id(raw))   # (r8, A2) ... but only once per scope, so the search and the final format read the same text
        if hit is not None and hit[0] is raw:
            return hit[1]
        return memo.put_subnote(raw, _normalise_note(raw))
    text = memo.notes.get(raw)
    if text is None:
        text = _normalise_note(raw)
        memo.put_note(raw, text)
    return text


def _normalise_note(raw: str) -> str:
    return " ".join(raw.split())


def _note(r: dict, limit: int = NOTE_MAX) -> str:
    text = _note_text(r.get("notes") or "")
    if not text:
        return NO_NOTE
    return text if len(text) <= limit else text[: limit - 3] + "..."


# An owner-ask line already carries kind and age, so its park reason is cut shorter (docs/roadmap.md has a 20000-byte budget).
OWNER_NOTE_MAX = 100


def _drain_line(open_n: int, landed: int, queued: int) -> str:
    if open_n == 0:
        return "product is drained (0 open)"
    if queued >= landed:
        return "does not drain (queued >= landed)"
    # net per day = (landed - queued) / WINDOW_DAYS; days = ceil(open / net), in integers.
    net = landed - queued
    days = -(-open_n * WINDOW_DAYS // net)
    return "at the 7-day mean, product drains in %d days" % days


def _stats(data: dict, collapsed: bool = False) -> tuple:
    """(open_rows, parked_rows, days, landed_by_day, queued_by_day) for product/playback rows and owner asks.
    collapsed (r3 A1): product/playback rows only, as the base counted them, so an owner ask of another kind adds no count digit."""
    rows = [r for r in data["rows"] if (r["kind"] in KINDS if collapsed else _counted(r))]
    if collapsed:   # (r3 pass-7 A1) a closed (parked or merged) owner ask of any kind is not in the counts either: zero bytes
        rows = [r for r in rows if r.get("origin") != OWNER or r["state"] not in CLOSED_STATES]
    open_rows = sorted((r for r in rows if r["state"] not in CLOSED_STATES), key=_sort_key)
    parked = sorted((r for r in rows if r["state"] == "parked"), key=_sort_key)
    last = _utc_day(data["generated_utc"])
    days = [last - timedelta(days=WINDOW_DAYS - 1 - i) for i in range(WINDOW_DAYS)]
    landed = {d: 0 for d in days}
    queued = {d: 0 for d in days}
    for r in rows:
        d = _utc_day(r["source_ledger_stamp"])
        if d in queued:
            queued[d] += 1
        if r["state"] == "merged":
            d = _utc_day(_landed_stamp(r))
            if d in landed:
                landed[d] += 1
    return open_rows, parked, days, landed, queued


def _owner_order(r: dict) -> tuple:
    return (_instant(_parked_since(r)), r["priority"], r["card"], _canonical(r))   # (r3 pass-7 A3) total order


def _render_stats(data: dict, collapsed: bool = False) -> tuple:
    """_stats plus the owed owner asks of its parked rows, longest-parked first: everything _render sorts, sorted once per row set
    (ROADMAP-RENDER-PARKED-BUDGET-1 r2 pass 3 A3 / pass 6 A1). The collapsed render lists no owner ask, so its order is empty.
    (r3, pass 7 A1) Also whether the board holds any owner row, scanned once here instead of once per _render."""
    open_rows, parked, days, landed, queued = _stats(data, collapsed)
    owner_parked = [] if collapsed else sorted((r for r in parked if _undelivered_owner_ask(r)), key=_owner_order)
    has_owner_row = any(r.get("origin") == OWNER for r in data["rows"])
    return open_rows, parked, days, landed, queued, owner_parked, has_owner_row


def _longest_owner_list(stats: tuple) -> int:
    """(r3, pass 7 A1) The longest list an owner cap limits: open owner asks of another kind, owed parked owner asks, and resolved owner asks
    of product/playback kind. Every cap at or above it renders the same text as OWNER_LIST_MAX, so render() never renders those caps."""
    open_rows, parked, _days, _landed, _queued, owner_parked, _has_owner = stats
    other_kind = sum(1 for r in open_rows if r["kind"] not in KINDS)
    closed_product = sum(1 for r in parked if r.get("origin") == OWNER and _resolution(r) and r["kind"] in KINDS)
    return max(other_kind, len(owner_parked), closed_product)


def drain_line(data: dict) -> str:
    """One line for the board snapshot (inflight.md); no trailing newline."""
    # (r4) _stats fills the day and row memos: a caller that never renders must not keep them
    open_rows, _parked, _days, landed, queued = _in_memo_scope(_stats, data)
    landed_total, queued_total = sum(landed.values()), sum(queued.values())
    return "Product drain: %d open, %d landed vs %d queued over %d UTC days (card-queue %s): %s" % (
        len(open_rows), landed_total, queued_total, WINDOW_DAYS, data["generated_utc"],
        _drain_line(len(open_rows), landed_total, queued_total))


def _budget_size(text: str) -> int:
    """The size the budget is held to: the file as a CRLF checkout (core.autocrlf=true) has it, the larger of the two line-break
    forms. test_roadmap_queue_parity.py measures docs/roadmap.md by st_size, so a board that fits only as LF text (r4 pass 1 A1:
    19972 LF bytes, 20039 CRLF) failed that test on a Windows checkout. Text holds no bare CR (cells and notes are printable)."""
    return len(text.replace("\n", "\r\n").encode("utf-8"))


def render(data: dict) -> str:
    """The roadmap text. Each owner list starts at OWNER_LIST_MAX rows and all of them shrink, one row at a time, while the file is
    over ROADMAP_BUDGET_BYTES (_budget_size); product and playback rows are never dropped (a file over budget at cap 0 is over on
    product alone). The collapsed tier drops resolved product-kind owner asks from "Parked with reason"; table rows are never dropped."""
    return _in_memo_scope(_render_tiers, data)


def _in_memo_scope(fn, *args):
    """Run fn(*args) in a memo scope of its own and return its result. (r3, pass 7 A1) The note, day and row memos live for one scope.
    (r5, sol r4 blocker) Each scope owns a fresh _Memo, installed in the _MEMO ContextVar and removed on exit (a nested scope gets its own and
    restores the outer one). Nothing is shared between scopes, so no scope reads another's entries or keeps them alive: r3 and r4 counted
    scopes in module globals, which let a render that overlapped another reuse the stale canonical text of a row edited since (an independent
    CLI queue read held the scope open) and kept every completed board until the count reached zero. Every public entry that fills a memo
    (render, drain_line, main's load) enters this scope, so no caller leaves a memo behind."""
    memo = _Memo()
    previous = _MEMO.get()
    # (r7, sol r6 blocker) An interrupt can land between any two lines, so the exit runs twice, the second time from a finally that encloses the
    # first: _release is idempotent, and wherever the first run was cut (even before its first line) the second finishes it. Installing sits
    # inside the try for the same reason. r6 reset a token that did not exist yet when the interrupt came between `set` and `try`, and closed the
    # memo only after the reset, so an interrupt in between left a populated memo in a context a callback had captured.
    # (r8, sol r7 A1) This is a function, not a `with` block over a @contextmanager generator: contextlib's __enter__ and __exit__ are frames of
    # their own, and an interrupt at the call of __exit__ (or the return of __enter__) never reaches the generator's finally, so the memo stayed
    # installed and open. Every try/finally here is in this frame, so there is no boundary between install and release that no finally covers.
    try:
        try:
            _MEMO.set(memo)
            return fn(*args)
        finally:
            _release(memo, previous)
    finally:
        _release(memo, previous)


def _release(memo: "_Memo", previous: "_Memo | None") -> None:
    """Hand the caller's memo back and empty this scope's. Idempotent. (r6) A callback's captured context still names this memo: closed and
    empty, it keeps no row."""
    _MEMO.set(previous)
    memo.close()


def _render_tiers(data: dict) -> str:
    # (ROADMAP-RENDER-PARKED-BUDGET-1 r2, pass 3 A3) the board is read and sorted once per row set, not once per tier: _stats depends on
    # `collapsed` only, never on the owner cap, so 26 owner caps re-sorting 22000 rows cost seconds the drift wrapper's 12 s deadline lacks.
    stats = _render_stats(data)   # (r2 pass 6 A1) the owed-owner-ask order too: 22000 of them re-sorted per cap took 14.8 s
    # (r3, pass 7 A1) a cap at or above the longest owner list renders the OWNER_LIST_MAX text, so the loop starts at that list's length:
    # an owner-free board renders once here, not 26 times. The result is the same text the full loop returned (test-pinned).
    for cap in range(min(OWNER_LIST_MAX, _longest_owner_list(stats)), -1, -1):
        text = _render(data, cap, stats=stats)
        if _budget_size(text) <= ROADMAP_BUDGET_BYTES:
            return text
    # (r3 A1 on 6c9167ce, hub ruling: FIX) cap 0 is still over budget, yet its count lines, the "(incl. N ...)" suffix and the
    # owner rows' drain counts still cost bytes. Collapse: render the board as the base did (product/playback rows only, an owner
    # ask of another kind not counted) and replace ALL owner output with OWNER_COLLAPSED_LINE, no longer than the placeholder it
    # replaces. Owner asks then add zero bytes to what the board renders without them; product rows are still never dropped.
    collapsed_stats = _render_stats(data, collapsed=True)
    collapsed = _render(data, 0, collapsed=True, stats=collapsed_stats)
    if _budget_size(collapsed) <= ROADMAP_BUDGET_BYTES:
        return collapsed
    # (r4 pass 2 A1, r7 A1) the owner section, the owner-aware header and the UTC-instant day reading all cost bytes the base never spent:
    # a product-only board that fit the budget at base (19999 CRLF bytes) was 20143, then 20001 with a closed owner ask, then 20001 with
    # an offset merged_utc. So the base's own algorithm is tried next: the file is the base's, byte for byte, for every input whose base file fit
    # and holds no resolved owner park and no tied rows (tied rows are put in one canonical order, which master left to input order); (r11 A1) a resolved one is labelled with its resolution, one line longer than master's, and (r13) when
    # that does not fit it is left out. (r10 A1) A candidate is taken only when it fits. Master lists every parked product-kind owner ask, uncapped and unlabelled: 112 of them made
    # the file 23006 bytes. Then the same algorithm runs on the board without its closed owner asks (the collapsed tier counts none of them
    # either, and they stay in card-queue.json), and when even that is over budget the collapsed text stands: product rows are never dropped.
    # (r10 A3) A candidate is None when the base's textual window leaves the date range: never a traceback. (r10 pass 2 A1) With no base
    # file to compare against, "over budget on product alone" cannot be told from an owner-aware overhead, so the board is refused (exit 2,
    # as _load refuses the same window) instead of written over budget. (r13) The base's textual window does not depend on which rows are
    # kept, so all three candidates are None together or none is.
    # (r13 blocker) owner_free can be LARGER than master's file (it re-adds "- (none parked)" in place of a shorter line, and a closed owner ask
    # that was the one queued row flips the drain line), so it does not bound the chain. The last candidate does: master's counts and master's
    # lines, minus only the resolved owner parks' lines and with no placeholder, so it is never larger than master's file. A board master fit
    # therefore always fits here, with every resolved owner park either shown with its resolution or left out, never shown without it.
    owner_free = dict(data, rows=[r for r in data["rows"] if r.get("origin") != OWNER or r["state"] not in CLOSED_STATES])
    base_available = False
    for candidate, omit_lines in ((data, False), (owner_free, False), (data, True)):
        text = _render_base(candidate, omit_resolved_owner_lines=omit_lines)
        if text is None:
            continue
        base_available = True
        if _budget_size(text) <= ROADMAP_BUDGET_BYTES:
            return text
    # (ROADMAP-RENDER-PARKED-BUDGET-1 r2, pass 4 A1) refused BEFORE the parked shrink: the shrink tier exists only where the base renders, so a
    # board with no base file is refused exactly as before this card, never written by a later tier.
    if not base_available:
        _die("this board is over the %d-byte budget in every owner-aware tier, and its generated_utc %r reads as a day whose %d-day window "
             "starts before 0001-01-01 as written, so the base file it would otherwise fall back to cannot be rendered" % (
                 ROADMAP_BUDGET_BYTES, data["generated_utc"], WINDOW_DAYS))
    # (ROADMAP-RENDER-PARKED-BUDGET-1) every tier above is over, and the "Parked with reason" section can be most of the file (the live board of
    # 2026-12-05: 25122 bytes collapsed, 16849 of them parked). Shrink that section only; the open table, the drain counts and the scope notes are
    # never touched, so this tier changes no file an earlier tier already fits. Nothing parked, nothing to shrink: never a new full-size tier.
    parked = [r for r in collapsed_stats[1] if r.get("origin") != OWNER]
    if parked:
        return _shrink_parked(data, collapsed_stats, parked)
    # (r3, pass 8 A1) nothing parked to shrink, yet the lean layout (the base's shorter header, no owner section, UTC days) can still fit where
    # the collapsed text does not (19999 vs 20146 bytes). The smaller of the two is written, so a fitting lean text always wins.
    lean = _render(data, 0, collapsed=True, lean=True, stats=collapsed_stats)
    return lean if _budget_size(lean) < _budget_size(collapsed) else collapsed


# (ROADMAP-RENDER-PARKED-BUDGET-1) the parked note lengths the last tier tries, longest first: NOTE_MAX, NOTE_MAX - step, ..., step, then 0
# (no note). (r2 pass 4 A3) NOTE_MAX is on the ladder: the lean layout was never tried at full length by any earlier tier.
PARKED_NOTE_STEP = 10
PARKED_LADDER = tuple(range(NOTE_MAX, 0, -PARKED_NOTE_STEP)) + (0,)


PARKED_MORE_LINE = "- ... and %d more parked (card-queue.json)"   # no "(P" after a card id, so it never reads as a parked card line


def _fits(text: str) -> bool:
    return _budget_size(text) <= ROADMAP_BUDGET_BYTES


def _parked_line(r: dict, note_max: int) -> str:
    """One ordinary "Parked with reason" line, its note cut to note_max characters (none below the "(no note)" marker's length)."""
    return "- %s (P%s)%s" % (r["card"], r["priority"], _note_tail(r, note_max))


def _shrink_parked(data: dict, stats: tuple, parked: list) -> str:
    """The collapsed text with only "Parked with reason" shrunk until the file fits (`parked`: its ordinary lines' rows, in order).
    Two layouts: the collapsed text, and (r2 pass 3 A1 / pass 4 A2) its lean variant (`_render(lean=True)`: the base's shorter header and no
    owner section; (pass 5 A1) on a board with an owner row of any kind, HEADER_LEAN_OWNER, no larger, points owner asks at card-queue.json,
    so an owner row adds zero bytes and an owed owner ask is never an ordinary parked line). Both read UTC days (pass 2 A2): the textual-day
    base file is never shrunk (pass 5 A2, DISTINGUISH: its counts can drop a landing inside the window). Per layout: the longest note on PARKED_LADDER that fits with every parked line, else the most note-free lines that fit behind
    one PARKED_MORE_LINE. The layout keeping the most (lines, then note length) wins; on a tie the collapsed text (r2 pass 4 A3).
    (r2 pass 3 A3) Arithmetic, not re-rendering: each layout's text before the parked lines is rendered once (with the board's stats already
    sorted), each line's budget bytes are summed (the CRLF budget size of a text is the sum of its lines'), and the cap is an exact linear
    scan over prefix sums, so the tier costs O(n) line formats, never O(log n) whole-board renders. The chosen text is rendered once.
    (r2 pass 3 A2) When no form fits (the note-free lines and the count line each overflow by a few bytes), the SMALLEST candidate is written,
    never the full-note text: over budget then only by the parked reference no form can drop (parked cards are never silently omitted)."""
    n = len(parked)
    tail = PARKED_MORE_LINE % n + "\n"
    heads = []
    for lean in (False, True):
        text = _render(data, 0, collapsed=True, lean=lean, parked_note_max=0, parked_cap=0, stats=stats)
        if not text.endswith(tail):   # the parked lines are the last thing a collapsed render writes; anything else is a bug here
            raise AssertionError("collapsed render does not end with its parked count line")
        heads.append((lean, _budget_size(text[: -len(tail)])))
    totals = {}

    def total(note_max: int) -> int:   # budget bytes of all n parked lines at this note length (cached: shared by both layouts)
        if note_max not in totals:
            totals[note_max] = sum(_budget_size(_parked_line(r, note_max) + "\n") for r in parked)
        return totals[note_max]

    note_free = [_budget_size(_parked_line(r, 0) + "\n") for r in parked]
    best, smallest = None, None   # (key, lean, note_max, cap); (size, lean, note_max, cap)
    for lean, head in heads:
        room = ROADMAP_BUDGET_BYTES - head
        for size, nm, cap in ((head + total(0), 0, None), (head + _budget_size(tail), 0, 0)):
            if smallest is None or size < smallest[0]:
                smallest = (size, lean, nm, cap)
        lo, hi = 0, len(PARKED_LADDER)   # a shorter note never lengthens a line, so the fitting notes are a suffix of the ladder
        while lo < hi:
            mid = (lo + hi) // 2
            if total(PARKED_LADDER[mid]) <= room:
                hi = mid
            else:
                lo = mid + 1
        if lo < len(PARKED_LADDER):
            choice = ((n, PARKED_LADDER[lo]), lean, PARKED_LADDER[lo], None)
        else:
            cap, used = None, 0   # caps 0..n-1, exact: the count line's digits shrink as the cap grows, so no monotonicity is assumed
            for c in range(n):
                if used + _budget_size(PARKED_MORE_LINE % (n - c) + "\n") <= room:
                    cap = c
                used += note_free[c]
            choice = None if cap is None else ((cap, 0), lean, 0, cap)
        if choice is not None and (best is None or choice[0] > best[0]):
            best = choice
    if best is None:
        best = (None,) + smallest[1:]
    _key, lean, note_max, cap = best
    return _render(data, 0, collapsed=True, lean=lean, parked_note_max=note_max, parked_cap=cap, stats=stats)


def _render_base(data: dict, omit_resolved_owner_lines: bool = False) -> "str | None":
    """fork/master's render, verbatim apart from the helpers it inlined: no origin, resolution or owner section, days read as stamp[:10]
    (not as UTC instants), the base header. A last render tier. (r13) With omit_resolved_owner_lines the rows are still counted as master
    counts them but a resolved owner park gets no line and no placeholder is added, so that text is never larger than master's file: a board
    that fit the budget at the base always has a fitting candidate here. (r10 A2) Rows tied on
    priority, stamp and card end on _canonical, so input order never decides; master left them in input order. (r10 A3) None when the
    7-day window, read from generated_utc's text, starts before 0001-01-01 (the loader checks the UTC reading, which can be a day later).
    (r11 A1) The one line it adds to master's: a parked owner ask closed with a resolution carries `owner ask, <resolution>` like the upper tiers."""
    def day(stamp: str) -> date:
        return datetime.strptime(stamp[:10], "%Y-%m-%d").date()

    def landed_stamp(r: dict) -> str:
        if r.get("merged_utc"):
            return r["merged_utc"]
        stamps = [r["source_ledger_stamp"]]
        if r.get("pinned_utc"):
            stamps.append(r["pinned_utc"])
        stamps += DECLARED_RX.findall(r.get("evidence") or "")
        return max(stamps)

    def sort_key(r: dict) -> tuple:
        return (r["priority"], r["source_ledger_stamp"], r["card"], _canonical(r))

    rows = [r for r in data["rows"] if r["kind"] in KINDS]
    open_rows = sorted((r for r in rows if r["state"] not in CLOSED_STATES), key=sort_key)
    parked = sorted((r for r in rows if r["state"] == "parked"), key=sort_key)
    last = day(data["generated_utc"])
    try:
        days = [last - timedelta(days=WINDOW_DAYS - 1 - i) for i in range(WINDOW_DAYS)]
    except OverflowError:
        return None
    landed = {d: 0 for d in days}
    queued = {d: 0 for d in days}
    for r in rows:
        d = day(r["source_ledger_stamp"])
        if d in queued:
            queued[d] += 1
        if r["state"] == "merged":
            d = day(landed_stamp(r))
            if d in landed:
                landed[d] += 1
    landed_total, queued_total = sum(landed.values()), sum(queued.values())
    scope = _scope_notes(data)
    out = [HEADER_BASE, "generated_from: %s" % data["generated_utc"], "", "## Open product and playback cards", "", *scope]
    out.append("| P | card | kind | state | queued since | order_chain |")
    out.append("|---|---|---|---|---|---|")
    for r in open_rows:
        out.append("| %s | %s | %s | %s | %s | %s |" % (
            r["priority"], r["card"], r["kind"], r["state"], r["source_ledger_stamp"][:10], _chain(r)))
    if not open_rows:
        out.append("| - | (none open) | - | - | - | - |")
    out += ["", "## Drain", "", "product+playback open: %d" % len(open_rows),
            "", "Window: the %d UTC days ending %s (the last day is partial)." % (WINDOW_DAYS, last.isoformat()),
            "Landed = merged rows by `merged_utc` when the row has one, else by the newest stamp "
            "(approximate: a lower bound on the merge time, not a measurement); "
            "queued = rows of any state by `source_ledger_stamp`.", "",
            "| day (UTC) | landed | queued |", "|---|---|---|"]
    for d in days:
        out.append("| %s | %d | %d |" % (d.isoformat(), landed[d], queued[d]))
    out.append("| total | %d | %d |" % (landed_total, queued_total))
    out += ["", _drain_line(len(open_rows), landed_total, queued_total), "", "## Parked with reason", "", *scope]
    for r in parked:
        # (r11 A1) a parked owner ask with a structured resolution says so, as `_render` does: done, refused and superseded must not read the
        # same. An owed one has no resolution to lose and stays master's line (r7 A1). When the label pushes the board over budget the
        # caller's next candidates leave the closed owner asks out; a row is never shown without the resolution it was closed with.
        resolved_owner = r.get("origin") == OWNER and _resolution(r)
        if resolved_owner and omit_resolved_owner_lines:
            continue
        label = ", owner ask, %s" % _resolution(r) if resolved_owner else ""
        out.append("- %s (P%s%s): %s" % (r["card"], r["priority"], label, _note(r)))
    if not parked:   # (r13) tests the rows, not the lines written: an omitted resolved park gets no placeholder, which can be longer than its line
        out.append("- (none parked)")
    return "\n".join(out) + "\n"


# The one owner line in the collapsed state; never longer than "- (no owner ask is parked)", so it adds no byte to the board.
OWNER_COLLAPSED_LINE = "- (see card-queue.json)"


NO_NOTE = "(no note)"


def _note_tail(r: dict, limit: int) -> str:
    """': <note>' cut to `limit` characters, or '' (the last tier's note-free parked line) when limit is shorter than the "(no note)"
    marker: (r1 A4) below that no note, not even the marker, is bounded by the limit."""
    return ": " + _note(r, limit) if limit >= len(NO_NOTE) else ""


def _whole(value: object) -> bool:
    return isinstance(value, int) and not isinstance(value, bool) and value >= 0


def _check_parked_limits(parked_note_max: object, parked_cap: object) -> None:
    """(r1 A5, r2 pass 4 A5) a cap counts whole rows and a note limit whole characters: a negative, fractional, NaN or bool value is refused,
    never rounded (0.5 listed no row yet counted one too few; NaN dropped every row; 10.5 reached a slice and raised TypeError)."""
    if parked_cap is not None and not _whole(parked_cap):
        raise ValueError("parked_cap must be None or an int >= 0, not %r" % (parked_cap,))
    if not _whole(parked_note_max):
        raise ValueError("parked_note_max must be an int >= 0, not %r" % (parked_note_max,))


def _render(data: dict, cap: int, collapsed: bool = False, parked_note_max: int = NOTE_MAX, parked_cap: "int | None" = None,
            lean: bool = False, stats: "tuple | None" = None) -> str:
    """One owner-aware render. `stats` is `_render_stats(data, collapsed)` when the caller already has it (render() sorts once per row set).
    (ROADMAP-RENDER-PARKED-BUDGET-1 r2) `lean` (collapsed only): the base's shorter header and no owner section; (pass 5 A1) on a board with
    an owner row of any kind the header is HEADER_LEAN_OWNER (no larger, it points owner asks at card-queue.json), so an owner row adds zero
    bytes here. Everything else is the collapsed text."""
    _check_parked_limits(parked_note_max, parked_cap)
    if lean and not collapsed:
        raise ValueError("lean applies to the collapsed render only")
    open_rows, parked, days, landed, queued, owner_parked, has_owner_row = stats if stats is not None else _render_stats(data, collapsed)
    if collapsed:   # (r3 A1) no parked owner ask is listed anywhere: OWNER_COLLAPSED_LINE stands for all of them
        parked = [r for r in parked if r.get("origin") != OWNER]
    generated = data["generated_utc"]
    last = days[-1]
    landed_total, queued_total = sum(landed.values()), sum(queued.values())

    scope = _scope_notes(data)
    header = (HEADER_LEAN_OWNER if has_owner_row else HEADER_BASE) if lean else HEADER
    out = [header, "generated_from: %s" % generated, "", "## Open product and playback cards", "", *scope]
    out.append("| P | card | kind | state | queued since | order_chain |")
    out.append("|---|---|---|---|---|---|")
    other_kind_seen = 0
    for r in open_rows:
        if r["kind"] not in KINDS:   # an owner ask of another kind (r2 A3 sibling): the first OWNER_LIST_MAX in table order are listed
            other_kind_seen += 1
            if other_kind_seen > cap:
                continue
        out.append("| %s | %s | %s | %s | %s | %s |" % (
            r["priority"], r["card"], _kind_cell(r), r["state"], _utc_day(r["source_ledger_stamp"]).isoformat(), _chain(r)))
    if not open_rows:
        out.append("| - | (none open) | - | - | - | - |")
    other_kind_asks = sum(1 for r in open_rows if r["kind"] not in KINDS)
    if other_kind_asks > cap:   # no leading digit cell, so the parity check never reads it as a card row
        out.append("| - | ... and %d more open owner asks of another kind (card-queue.json) | - | - | - | - |" % (
            other_kind_asks - cap))
    open_line = "product+playback open: %d" % len(open_rows)
    if other_kind_asks:
        open_line += " (incl. %d owner ask%s of another kind)" % (other_kind_asks, "" if other_kind_asks == 1 else "s")

    out += ["", "## Drain", "", open_line,
            "", "Window: the %d UTC days ending %s (the last day is partial)." % (WINDOW_DAYS, last.isoformat()),
            "Landed = merged rows by `merged_utc` when the row has one, else by the newest stamp "
            "(approximate: a lower bound on the merge time, not a measurement); "
            "queued = rows of any state by `source_ledger_stamp`.", "",
            "| day (UTC) | landed | queued |", "|---|---|---|"]
    for d in days:
        out.append("| %s | %d | %d |" % (d.isoformat(), landed[d], queued[d]))
    out.append("| total | %d | %d |" % (landed_total, queued_total))
    generated_at = _instant(generated)
    other_parked = [r for r in parked if not _undelivered_owner_ask(r)]
    out += ["", _drain_line(len(open_rows), landed_total, queued_total), ""]
    if not lean:   # (r2, pass 5 A1) the lean text has no owner section, as the base has none; its header carries the owner pointer
        out += ["## Parked owner asks", ""]
        for r in owner_parked[:cap]:   # r2 A3: the longest-parked `cap` (OWNER_LIST_MAX unless the budget is short), then one count line
            since = _parked_since(r)
            age = max(0, math.floor((generated_at - _instant(since)) / 86400))   # elapsed whole days between exact instants, not a date difference
            out.append("- %s (P%s, %s): parked %d d (since %s): %s" % (
                r["card"], r["priority"], r["kind"], age, _utc_day(since).isoformat(), _note(r, OWNER_NOTE_MAX)))
        if len(owner_parked) > cap:
            out.append("- ... and %d more owner asks parked (card-queue.json)" % (len(owner_parked) - cap))
        if collapsed and has_owner_row:
            out.append(OWNER_COLLAPSED_LINE)   # (r3 A1) the one owner line: no list, no count, no suffix
        elif not owner_parked:
            out.append("- (no owner ask is parked)")
        out.append("")
    out += ["## Parked with reason", "", *scope]
    # every owner row here carries a resolution (an unresolved one is owed, above). One of another kind is tooling churn: counted, not listed.
    closed_other = [r for r in other_parked if r.get("origin") == OWNER and r["kind"] not in KINDS]
    closed_product_seen = 0   # (r2 pass-4 A2) resolved owner asks of product/playback kind are an owner list too: capped like the others
    parked_seen = 0   # (ROADMAP-RENDER-PARKED-BUDGET-1) parked product/playback rows listed so far, against parked_cap
    for r in other_parked:
        if r.get("origin") == OWNER:
            if r["kind"] in KINDS:
                closed_product_seen += 1
                if closed_product_seen <= cap:
                    out.append("- %s (P%s, owner ask, %s)%s" % (r["card"], r["priority"], _resolution(r), _note_tail(r, parked_note_max)))
            continue
        parked_seen += 1
        if parked_cap is None or parked_seen <= parked_cap:
            out.append(_parked_line(r, parked_note_max))
    if parked_cap is not None and parked_seen > parked_cap:
        out.append(PARKED_MORE_LINE % (parked_seen - parked_cap))
    if closed_product_seen > cap:
        out.append("- ... and %d more owner asks closed with a resolution (card-queue.json)" % (closed_product_seen - cap))
    if closed_other:
        counts = ["%s %d" % (v, n) for v in RESOLUTIONS for n in [sum(1 for r in closed_other if _resolution(r) == v)] if n]
        out.append("- %d owner ask%s of another kind %s closed with a resolution (%s; card-queue.json)" % (
            len(closed_other), "" if len(closed_other) == 1 else "s", "is" if len(closed_other) == 1 else "are", ", ".join(counts)))
    if not other_parked:
        out.append("- (none parked)")
    return "\n".join(out) + "\n"


def _stamp_problem(value: object) -> str:
    """'' when `value` is a stamp the renderer reads exactly, else why it is not (r2 pass-4 A1/A5/A7: the whole stamp is checked,
    not its date prefix). Accepted: YYYY-MM-DD (that day's UTC midnight), or YYYY-MM-DD[T ]HH:MM[:SS[.f]][Z|+HH:MM|-HH:MM]."""
    if not isinstance(value, str):
        return "not a string"
    spaces = [i for i, c in enumerate(value) if c.isspace()]   # (r3 A3) str.isspace(): CR, LF, TAB, VT, FF, NBSP, U+2003 ...
    if spaces and not (spaces == [10] and value[10] == " "):   # only the single-space date/time separator at index 10
        return "whitespace inside or around the stamp"
    if _DATE_ONLY_RX.fullmatch(value):
        try:
            _day(value)
        except ValueError:
            return "no such date"
        return ""
    m = _STAMP_RX.fullmatch(value)   # (r2 pass-5 A2) the stamp as written: a CR, LF or space around it is not stripped into validity
    if not m or "\n" in value:
        return "not a date or a date-time stamp"
    y, mo, d, h, mi = (int(m.group(i)) for i in range(1, 6))
    if h > 23 or mi > 59 or int(m.group(6) or 0) > 59:
        return "hour, minute or second out of range"
    try:
        date(y, mo, d)
    except ValueError:
        return "no such date"
    if len(m.group(7) or "") > FRACTION_MAX_DIGITS:
        return "more than %d fractional digits" % FRACTION_MAX_DIGITS
    tz = m.group(8)
    if tz and tz.upper() != "Z" and (int(tz[1:3]) > 23 or int(tz[-2:]) > 59):
        return "offset out of range"
    try:
        date(1970, 1, 1) + timedelta(seconds=math.floor(_instant(value)))
    except OverflowError:
        return "its UTC day is outside 0001-01-01..9999-12-31"
    return ""


def _utf8_ok(text: str) -> bool:
    try:
        text.encode("utf-8")
    except UnicodeEncodeError:
        return False
    return True


# (r4, r3 OPEN A1) the deepest nesting of arrays and objects a queue may hold. Live rows nest to about four (queue, rows, row,
# order_chain); an extra field thousands of levels deep passed _load and made json.dumps (_canonical and its callers) raise
# RecursionError. 64 is far above any live shape and far below the interpreter's recursion limit.
MAX_NESTING = 64


def _nesting_exceeds(data: object, limit: int = MAX_NESTING) -> bool:
    """True when `data` holds arrays or objects nested more than `limit` levels deep (the top-level value is level 1). Iterative
    and path-free, so the walk itself is linear in the size of the input and cannot recurse however deep that input is."""
    stack = [(data, 1)]
    while stack:
        value, depth = stack.pop()
        if isinstance(value, dict):
            children = value.values()
        elif isinstance(value, list):
            children = value
        else:
            continue
        if depth > limit:
            return True
        stack.extend((child, depth + 1) for child in children)
    return False


def _non_utf8_text(data: object) -> str:
    """'' when every string in the parsed queue (dict keys included, at any depth) encodes as UTF-8, else the JSON path of the
    first one that does not (r3 A2 on 6c9167ce: a lone surrogate in `state` or `order_chain` passed _load and then crashed the
    UTF-8 budget measure). Iterative, so a deep queue cannot add a RecursionError. The path is ascii() text, safe for stderr."""
    stack = [("$", data)]
    while stack:
        where, value = stack.pop()
        if isinstance(value, str):
            if not _utf8_ok(value):
                return where
        elif isinstance(value, dict):
            for k, v in value.items():
                key_where = "%s[%s]" % (where, ascii(k))
                if isinstance(k, str) and not _utf8_ok(k):
                    return key_where + " (the key)"
                stack.append((key_where, v))
        elif isinstance(value, list):
            stack.extend(("%s[%d]" % (where, i), v) for i, v in enumerate(value))
    return ""


# (r3 pass-7 A2) text that lands in a table cell (state, order_chain.chain, order_chain.predecessor) is one printable line with
# no pipe: a line break there wrote a forged "| 3 | FORGED | ..." row that the parity reader counted as a card.
CELL_MAX = 120


def _cell_problem(value: object) -> str:
    """'' when `value` can stand in one table cell, else why not. str.isprintable() is False for CR, LF, TAB, U+2028, ESC ..."""
    if not isinstance(value, str):
        return "is not a string"
    if "|" in value or not value.isprintable():
        return "holds a pipe, a line break or another unprintable character"
    if len(value) > CELL_MAX:
        return "is longer than %d characters" % CELL_MAX
    return ""


def _valid_stamp(value: object) -> bool:
    return not _stamp_problem(value)


def _check_row(path: Path, i: int, r: dict) -> None:
    where = "%s row %d (%s)" % (path, i, r["card"])
    for key in ("source_ledger_stamp", "pinned_utc", "merged_utc"):
        if r.get(key) is not None and not _valid_stamp(r[key]):
            _die("%s has a malformed %s: %r (want YYYY-MM-DD...)" % (where, key, r[key]))
    for key in ("evidence", "notes", "origin"):
        if r.get(key) is not None and not isinstance(r[key], str):
            _die("%s has a non-string %s" % (where, key))
        if isinstance(r.get(key), str) and not _utf8_ok(r[key]):   # (r2 pass-5 A3) a lone surrogate cannot be written as UTF-8
            _die("%s has a %s that is not valid UTF-8 text (a lone surrogate)" % (where, key))
    res = r.get("resolution")   # r2 A1: a closed vocabulary; null is the same as absent (no resolution, so an owner ask stays owed)
    if res is not None and not (isinstance(res, str) and res in RESOLUTIONS):
        _die("%s has a bad resolution: %r (want one of %s, or none)" % (where, res, "|".join(RESOLUTIONS)))
    for token in DECLARED_TOKEN_RX.findall(r.get("evidence") or ""):
        token = token.rstrip(TOKEN_TRAILING_PUNCT)
        stamp = DECLARED_RX.fullmatch("declared@" + token)
        if not stamp or not _valid_stamp(stamp.group(1)):
            _die("%s has a malformed declared@ stamp in evidence: 'declared@%s' "
                 "(want declared@YYYY-MM-DDTHH:MM:SSZ)" % (where, token))
    oc = r.get("order_chain")
    if oc is None:
        return
    if not isinstance(oc, dict):
        _die("%s has an order_chain that is not an object: %r" % (where, oc))
    if not isinstance(oc.get("chain"), str):
        _die("%s has an order_chain without a string chain" % where)
    if not isinstance(oc.get("index"), int) or isinstance(oc["index"], bool):
        _die("%s has an order_chain without an integer index" % where)
    if oc.get("predecessor") is not None and not isinstance(oc["predecessor"], str):
        _die("%s has an order_chain with a non-string predecessor" % where)
    for key in ("chain", "predecessor"):   # (r3 pass-7 A2) both land in the order_chain cell of the open table
        if oc.get(key) is not None and _cell_problem(oc[key]):
            _die("%s has an order_chain whose %s %s: %r" % (where, key, _cell_problem(oc[key]), oc[key]))


def _check_scope_notes(path: Path, notes: object) -> None:
    if notes is None:
        return
    if not isinstance(notes, list):
        _die("%s has a scope_notes that is not a list: %r" % (path, notes))
    for i, n in enumerate(notes):
        if not isinstance(n, dict) or not all(isinstance(n.get(k), str) and n[k].strip() and _utf8_ok(n[k]) for k in ("title", "text")):
            _die("%s scope_notes entry %d needs a non-empty string title and text: %r" % (path, i, n))
        if not all(n[k].isprintable() for k in ("title", "text")):   # (r3 pass-7 A2 sibling) one paragraph line: no forged table row
            _die("%s scope_notes entry %d has a line break or an unprintable character in its title or text: %r" % (path, i, n))


def _load(path: Path) -> dict:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        _die("cannot read %s: %s" % (path, exc))
    except RecursionError:   # (r4) the parser itself gives up at about 10,000 levels: the same bad input, one step earlier
        _die("%s nests JSON more than %d levels deep" % (path, MAX_NESTING))
    if _nesting_exceeds(data):   # (r4 A1) before any later step: every json.dumps below then runs on a bounded value
        _die("%s nests JSON more than %d levels deep" % (path, MAX_NESTING))
    if not isinstance(data, dict) or data.get("schema") != SCHEMA or not isinstance(data.get("rows"), list):
        _die("%s is not a %s file" % (path, SCHEMA))
    if not isinstance(data.get("generated_utc"), str):
        _die("%s has no generated_utc" % path)
    if not _valid_stamp(data["generated_utc"]):
        _die("%s has a malformed generated_utc: %r (want YYYY-MM-DD...)" % (path, data["generated_utc"]))
    try:   # (r2 pass-4 A6) the 7-day window ends on generated_utc's UTC day: its first day must exist too
        _utc_day(data["generated_utc"]) - timedelta(days=WINDOW_DAYS - 1)
    except OverflowError:
        _die("%s has a generated_utc whose %d-day window starts before 0001-01-01: %r" % (path, WINDOW_DAYS, data["generated_utc"]))
    _check_scope_notes(path, data.get("scope_notes"))
    for i, r in enumerate(data["rows"]):
        missing = [k for k in REQUIRED if not isinstance(r, dict) or r.get(k) is None]
        if missing:
            _die("%s row %d lacks %s" % (path, i, ", ".join(missing)))
        if not isinstance(r["card"], str) or not CARD_RX.fullmatch(r["card"]):
            _die("%s row %d has a bad card id: %r (want letters, digits, '.', '_', '-'; at most 120)" % (path, i, r["card"]))
        if not isinstance(r["kind"], str) or not KIND_RX.fullmatch(r["kind"]):
            _die("%s row %d (%s) has a bad kind: %r (want letters, digits, ' ', '.', '_', '-'; at most 40)" % (path, i, r["card"], r["kind"]))
        if not isinstance(r["priority"], int):
            _die("%s row %d (%s) has a non-integer priority" % (path, i, r["card"]))
        if _cell_problem(r["state"]):   # (r3 pass-7 A2) the state cell of the open table
            _die("%s row %d (%s) has a bad state: %r %s" % (path, i, r["card"], r["state"], _cell_problem(r["state"])))
        _check_row(path, i, r)
    # (r3 A2) the class fix: the named per-field checks above keep their messages; this walk refuses every other string too.
    bad = _non_utf8_text(data)
    if bad:
        _die("%s has text that is not valid UTF-8 (a lone surrogate) at %s" % (path, bad))
    return data


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Render docs/roadmap.md from card-queue.json.")
    ap.add_argument("--card-queue", required=True, type=Path, help="board-local card-queue.json")
    ap.add_argument("--out", type=Path, help="the roadmap file to write or check (required unless --drain-line)")
    ap.add_argument("--check", action="store_true", help="exit 1 when --out differs; write nothing")
    ap.add_argument("--drain-line", action="store_true",
                    help="print the one-line drain summary for the board snapshot; write nothing")
    args = ap.parse_args(argv)

    data = _in_memo_scope(_load, args.card_queue)   # (r4) _load reads the generated_utc day through the memo
    if args.drain_line:
        print(drain_line(data))
        return 0
    if args.out is None:
        ap.error("--out is required unless --drain-line")
    text = render(data)
    if args.check:
        try:
            on_disk = args.out.read_bytes().decode("utf-8").replace("\r\n", "\n")
        except OSError:
            print("render_roadmap: %s is missing" % args.out, file=sys.stderr)
            return 1
        except UnicodeDecodeError:   # (r4 advisory A3) bytes that are not UTF-8 differ from the render: a comparison status, not a traceback
            print("render_roadmap: %s is stale (not valid UTF-8); re-run without --check" % args.out, file=sys.stderr)
            return 1
        if on_disk != text:
            print("render_roadmap: %s is stale; re-run without --check" % args.out, file=sys.stderr)
            return 1
        return 0
    args.out.write_bytes(text.encode("utf-8"))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
