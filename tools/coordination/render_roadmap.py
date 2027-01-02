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

Split (ROADMAP-RENDER-PARKED-SPLIT-1): the tracked roadmap is rendered with `--parked-out docs/roadmap-parked.md`. The "Parked with
reason" section then goes to that file (own header, own generated_from line, own PARKED_BUDGET_BYTES budget, notes cut to the widest
PARKED_NOTE_WIDTHS entry that fits) and docs/roadmap.md keeps the heading with one pointer line. The tier is the single file's
(render()), so docs/roadmap.md above that heading is the single file's text: it changes with the parked product and playback backlog
only where render()'s tier does (a parked owner ask is listed above the heading, in the main file's own owner section; r8 pass 12 A4) (an owner list cap, the collapsed tier, the base tier, the collapsed fallback), so it can grow by a tier step (r7 pass 11 A4:
the base tier's file is smaller than the collapsed fallback's), is constant past the last tier, and is never written over its
budget (main() refuses the pair). `--check`
then compares both files. Without --parked-out, an existing <out stem>-parked<out suffix> beside --out is used as the parked file
(a split pair stays split); with none, the output is the single file it always was (the hub's untracked live copy). --out and
--parked-out must be distinct files with a relative path between them, and neither may be the --card-queue file (exit 2). Every
write, and every restore after a failed write, replaces the directory entry (_put: a temp file made exclusively in the output's own
folder, fsynced, then os.replace), never writes through an existing file, so a hard link made to the --card-queue file between a check
and the write cannot receive rendered bytes (r4 pass 7 A1). A failed write restores the old bytes and says which file, if any, it
could not restore. The cost: another hard link to an output name keeps the OLD bytes (the name written is the renderer's).

Single-writer contract (hub ruling, HUB-TICK 20261216T1900Z): ONE renderer process writes a docs/roadmap.md + docs/roadmap-parked.md
pair at a time (the hub tick, or a lane in its own worktree). There is no lock. A second writer interleaving its reads and writes with
this run's (finishing between this run's rollback compare and its restore, or landing its main file between this run's two read-backs)
is outside the contract and not defended against. What does bound a broken pair: the pointer line carries the sha256 of the parked
text, so --check and the hosted parity test refuse any pair that was not rendered together; and neither output is ever written when it
is the --card-queue file, checked again right before each write and each restore.

Usage:
    py -3 tools/coordination/render_roadmap.py --card-queue <card-queue.json> --out docs/roadmap.md --parked-out docs/roadmap-parked.md
    py -3 tools/coordination/render_roadmap.py --card-queue <card-queue.json> --out docs/roadmap.md --parked-out docs/roadmap-parked.md --check
    py -3 tools/coordination/render_roadmap.py --card-queue <card-queue.json> --out <single-file.md>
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
"""

from __future__ import annotations

import argparse
import errno
import hashlib
import json
import re
import signal
import stat
import sys
import tempfile
import calendar
from datetime import date, datetime, timedelta
from fractions import Fraction   # exact instants: a rational number has no precision context to round in
import math
import os
from pathlib import Path
from urllib.parse import quote, unquote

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


def _utc_day(stamp: str) -> date:
    """The UTC calendar day of a stamp (an offset can move it off the date its text starts with)."""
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
    whose stamps name the same instant, e.g. 00:00:00Z and 01:00:00+01:00) render in one order whatever the input order."""
    return json.dumps(r, sort_keys=True, ensure_ascii=True)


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


def _note(r: dict, limit: int = NOTE_MAX) -> str:
    text = " ".join((r.get("notes") or "").split())
    if not text:
        return "(no note)"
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


def drain_line(data: dict) -> str:
    """One line for the board snapshot (inflight.md); no trailing newline."""
    open_rows, _parked, _days, landed, queued = _stats(data)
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
    return _choose(data, lambda text: _budget_size(text) <= ROADMAP_BUDGET_BYTES)()


def _choose(data: dict, fits) -> "object":
    """The first render tier whose text `fits`, as a callable `tier(note_max=NOTE_MAX) -> text` (ROADMAP-RENDER-PARKED-SPLIT-1). render()
    is this chain with the whole-text budget measure, unchanged; render_split() takes the same tier and re-renders its parked notes.
    note_max only cuts the notes of the "Parked with reason" lines, so it never changes the text above that heading."""
    for cap in range(OWNER_LIST_MAX, -1, -1):
        tier = lambda note_max=NOTE_MAX, cap=cap: _render(data, cap, note_max=note_max)
        if fits(tier()):
            return tier
    collapsed_tier = lambda note_max=NOTE_MAX: _render(data, 0, collapsed=True, note_max=note_max)
    # (r3 A1 on 6c9167ce, hub ruling: FIX) cap 0 is still over budget, yet its count lines, the "(incl. N ...)" suffix and the
    # owner rows' drain counts still cost bytes. Collapse: render the board as the base did (product/playback rows only, an owner
    # ask of another kind not counted) and replace ALL owner output with OWNER_COLLAPSED_LINE, no longer than the placeholder it
    # replaces. Owner asks then add zero bytes to what the board renders without them; product rows are still never dropped.
    if fits(collapsed_tier()):
        return collapsed_tier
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
        tier = lambda note_max=NOTE_MAX, c=candidate, o=omit_lines: _render_base(c, omit_resolved_owner_lines=o, note_max=note_max)
        text = tier()
        if text is None:
            continue
        base_available = True
        if fits(text):
            return tier
    if not base_available:
        _die("this board is over the %d-byte budget in every owner-aware tier, and its generated_utc %r reads as a day whose %d-day window "
             "starts before 0001-01-01 as written, so the base file it would otherwise fall back to cannot be rendered" % (
                 ROADMAP_BUDGET_BYTES, data["generated_utc"], WINDOW_DAYS))
    return collapsed_tier


def _render_base(data: dict, omit_resolved_owner_lines: bool = False, note_max: int = NOTE_MAX) -> "str | None":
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
        out.append("- %s (P%s%s): %s" % (r["card"], r["priority"], label, _note(r, note_max)))
    if not parked:   # (r13) tests the rows, not the lines written: an omitted resolved park gets no placeholder, which can be longer than its line
        out.append("- (none parked)")
    return "\n".join(out) + "\n"


# The one owner line in the collapsed state; never longer than "- (no owner ask is parked)", so it adds no byte to the board.
OWNER_COLLAPSED_LINE = "- (see card-queue.json)"


def _render(data: dict, cap: int, collapsed: bool = False, note_max: int = NOTE_MAX) -> str:
    open_rows, parked, days, landed, queued = _stats(data, collapsed)
    if collapsed:   # (r3 A1) no parked owner ask is listed anywhere: OWNER_COLLAPSED_LINE stands for all of them
        parked = [r for r in parked if r.get("origin") != OWNER]
    generated = data["generated_utc"]
    last = days[-1]
    landed_total, queued_total = sum(landed.values()), sum(queued.values())

    scope = _scope_notes(data)
    out = [HEADER, "generated_from: %s" % generated, "", "## Open product and playback cards", "", *scope]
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
    owner_parked = sorted((r for r in parked if _undelivered_owner_ask(r)),
                          key=lambda r: (_instant(_parked_since(r)), r["priority"], r["card"], _canonical(r)))   # (r3 pass-7 A3) total order
    generated_at = _instant(generated)
    other_parked = [r for r in parked if not _undelivered_owner_ask(r)]
    out += ["", _drain_line(len(open_rows), landed_total, queued_total), ""]
    out += ["## Parked owner asks", ""]
    for r in owner_parked[:cap]:   # r2 A3: the longest-parked `cap` (OWNER_LIST_MAX unless the budget is short), then one count line
        since = _parked_since(r)
        age = max(0, math.floor((generated_at - _instant(since)) / 86400))   # elapsed whole days between exact instants, not a date difference
        out.append("- %s (P%s, %s): parked %d d (since %s): %s" % (
            r["card"], r["priority"], r["kind"], age, _utc_day(since).isoformat(), _note(r, OWNER_NOTE_MAX)))
    if len(owner_parked) > cap:
        out.append("- ... and %d more owner asks parked (card-queue.json)" % (len(owner_parked) - cap))
    if collapsed and any(r.get("origin") == OWNER for r in data["rows"]):
        out.append(OWNER_COLLAPSED_LINE)   # (r3 A1) the one owner line: no list, no count, no suffix
    elif not owner_parked:
        out.append("- (no owner ask is parked)")
    out.append("")
    out += ["## Parked with reason", "", *scope]
    # every owner row here carries a resolution (an unresolved one is owed, above). One of another kind is tooling churn: counted, not listed.
    closed_other = [r for r in other_parked if r.get("origin") == OWNER and r["kind"] not in KINDS]
    closed_product_seen = 0   # (r2 pass-4 A2) resolved owner asks of product/playback kind are an owner list too: capped like the others
    for r in other_parked:
        if r.get("origin") == OWNER:
            if r["kind"] in KINDS:
                closed_product_seen += 1
                if closed_product_seen <= cap:
                    out.append("- %s (P%s, owner ask, %s): %s" % (r["card"], r["priority"], _resolution(r), _note(r, note_max)))
            continue
        out.append("- %s (P%s): %s" % (r["card"], r["priority"], _note(r, note_max)))
    if closed_product_seen > cap:
        out.append("- ... and %d more owner asks closed with a resolution (card-queue.json)" % (closed_product_seen - cap))
    if closed_other:
        counts = ["%s %d" % (v, n) for v in RESOLUTIONS for n in [sum(1 for r in closed_other if _resolution(r) == v)] if n]
        out.append("- %d owner ask%s of another kind %s closed with a resolution (%s; card-queue.json)" % (
            len(closed_other), "" if len(closed_other) == 1 else "s", "is" if len(closed_other) == 1 else "are", ", ".join(counts)))
    if not other_parked:
        out.append("- (none parked)")
    return "\n".join(out) + "\n"


# ROADMAP-RENDER-PARKED-SPLIT-1: the parked backlog grows every day and every product/playback park is listed (never dropped), so a
# single tracked file outgrew ROADMAP_BUDGET_BYTES (25487 B on 2026-12-16). With --parked-out the "Parked with reason" section is written
# to its own file and the main file keeps the heading and one pointer line. The tier is the one render() picks for the single file
# (r2 adversary A1): the main file above the parked heading is the single file's text byte for byte, so a consumer that renders the single
# file (the hub's drift detector, the hourly live copy) reads the same open table and notes as the tracked main file. So the main file
# changes with the parked count (parks outside the drain window) exactly where render()'s tier changes, and only there (r7 pass 11 A4: a
# tier step can make it larger, base 1885 -> collapsed fallback 2026 CRLF bytes); past the collapsed fallback it is constant.
# The parked file has its own budget (docs/22 working-tier soft cap); its notes are cut to the widest PARKED_NOTE_WIDTHS entry that fits.
# Past the narrowest width the file is over budget and the parity test turns red. The note cut never drops a line; which lines the section
# holds (the OWNER_LIST_MAX cap on resolved owner asks, the collapsed tier) is render()'s choice, unchanged by the split (r2 A4).
PARKED_HEADING = "## Parked with reason"
PARKED_BUDGET_BYTES = 25000
PARKED_NOTE_WIDTHS = (NOTE_MAX, 100, 60, 30)
PARKED_HEADER = """\
# MLV-App parked product cards

Rendered by `tools/coordination/render_roadmap.py` from the board's `card-queue.json`
(gitignored, absent from hosted checkouts) in the same run as %(main)s,
whose "Parked with reason" section this is. Do not edit by hand: re-render both files.
Park notes are cut to %(width)d characters against this file's %(budget)d-byte budget.
"""


def _split_at_parked(text: str) -> tuple:
    """(everything before the "Parked with reason" heading, the section from that heading to the end). Every tier writes the
    heading exactly once as its own line; anything else is a renderer defect, refused rather than split at a guess."""
    marker = "\n" + PARKED_HEADING + "\n"
    if text.count(marker) != 1:
        _die("internal: the rendered roadmap holds %d %r heading lines, want exactly 1" % (text.count(marker), PARKED_HEADING))
    i = text.index(marker) + 1
    return text[:i], text[i:]


def _md_link(rel: str) -> str:
    """A Markdown link to the relative path `rel` (r2 A8): the label escapes the characters that end or open a label, and the
    destination is percent-encoded, so a space, '#', '(' or ')' in a file or folder name still makes a working link. (r3 A10) A
    backtick or '<' opens a code span, an autolink or raw HTML, which bind tighter than the link brackets and would swallow the closing
    bracket: both are escaped too."""
    label = re.sub(r"([\\\[\]`<])", r"\\\1", rel)
    return "[%s](%s)" % (label, quote(rel, safe="/-._~"))


def parked_digest(parked_text: str) -> str:
    """sha256 (hex) of the parked file's text with LF line breaks, as the main file's pointer line carries it (r3 A7, A9): a pair whose
    parked file is from another render (one-sided re-render, a mixed pair from two same-second snapshots, two racing writers) has a
    pointer that names other bytes. A CRLF checkout reads back as the same text (no bare CR is ever rendered)."""
    return hashlib.sha256(parked_text.replace("\r\n", "\n").encode("utf-8")).hexdigest()


def _main_text(head: str, parked_link: str, parked_text: str) -> str:
    return "%s%s\n\nListed in %s, rendered from the same `card-queue.json` snapshot in the same run (sha256 %s).\n" % (
        head, PARKED_HEADING, _md_link(parked_link), parked_digest(parked_text))


def render_split(data: dict, parked_link: str = "roadmap-parked.md", main_link: str = "roadmap.md") -> tuple:
    """(main text, parked text) for --parked-out; the links are relative paths. The tier is render()'s, always (r2 A1; r3 A1, A2): the
    main file is the single file's text up to the "Parked with reason" heading plus one pointer line, so its open table is the one the
    hub's drift detector reads from the single file. The parked file is that tier's section, every line of it, under its own header and
    generated_from line, with the notes cut to the widest PARKED_NOTE_WIDTHS entry that fits. The pointer can cost more than a short
    section, so the main file can be over its budget where the single file is not: main() refuses that pair (exit 2) rather than pick
    another tier, which could drop an open owner row the single file lists."""
    tier = _choose(data, lambda text: _budget_size(text) <= ROADMAP_BUDGET_BYTES)
    for width in PARKED_NOTE_WIDTHS:
        section = _split_at_parked(tier(note_max=width))[1]
        parked = "%s\ngenerated_from: %s\n\n%s" % (
            PARKED_HEADER % {"main": _md_link(main_link), "width": width, "budget": PARKED_BUDGET_BYTES}, data["generated_utc"], section)
        if _budget_size(parked) <= PARKED_BUDGET_BYTES:
            break
    return _main_text(_split_at_parked(tier())[0], parked_link, parked), parked


def _resolve(path: Path) -> Path:
    """The file `path` names, resolved ONCE (r3 A3, A4; pass 4 A2, A8): every symbolic link and 8.3 alias in it resolved, an absent tail
    kept as written, a Windows extended-length prefix dropped where the plain form says the same. main() checks identities on these
    paths and _write_all writes these same paths, so a link changed between the check and the write cannot redirect a write."""
    text = os.path.realpath(path)
    plain = None
    if text.startswith("\\\\?\\UNC\\"):
        plain = "\\\\" + text[8:]
    elif text.startswith("\\\\?\\") and text[5:6] == ":":
        plain = text[4:]
    # (pass 5 A5) only when the plain spelling names the same path: Win32 parsing trims a trailing '.' or space and maps a device name,
    # so '\\?\C:\x\parked.md.' (literal) and 'C:\x\parked.md' are two files; such a path keeps its prefix
    if plain is not None and os.path.normcase(os.path.abspath(plain)) == os.path.normcase(plain):
        text = plain
    return Path(text)


def _parts(path: str) -> tuple:
    """(drive read without case, the folder and file names as spelled) of a RESOLVED path. A drive letter or a UNC server and share is
    one volume whatever its case; a name is not (r7 pass 9 A1: NTFS folders can be case-sensitive, and realpath already gives every
    existing name its on-disk case, so two spellings of one existing folder are one string)."""
    drive, rest = os.path.splitdrive(path)
    if os.altsep:
        rest = rest.replace(os.altsep, os.sep)
    return os.path.normcase(drive), [name for name in rest.split(os.sep) if name]


def _link(target: Path, from_file: Path) -> str:
    """The relative path from from_file's folder to target (forward slashes), both RESOLVED (_resolve; pass 4 A8: abspath folded
    'hop/..' before the link 'hop' was followed, so the link named the wrong folder). ValueError when there is none (another volume).
    Names are compared as spelled (r7 pass 9 A1): os.path.relpath on Windows folds case, so with case-sensitive folders A and a it
    linked A\\roadmap.md to roadmap-parked.md beside itself instead of ../a/roadmap-parked.md."""
    t_drive, t_names = _parts(str(target))
    f_drive, f_names = _parts(os.path.dirname(str(from_file)))
    if t_drive != f_drive:
        raise ValueError("path is on mount %r, start on mount %r" % (t_drive, f_drive))
    common = 0
    while common < min(len(t_names), len(f_names)) and t_names[common] == f_names[common]:
        common += 1
    return "/".join([".."] * (len(f_names) - common) + t_names[common:]) or "."


def _identity(path: Path) -> str:
    """The identity of a RESOLVED path (_resolve): its spelling, with only the drive read without case (r7 pass 9 A1 sibling: a case
    fold read roadmap.md and ROADMAP.md in one case-sensitive folder as one file). realpath gives an existing file its on-disk case, so
    two spellings of it are one string; two links to one ABSENT target resolve to the same string, where os.path.samefile raises (r3
    A3). Two absent spellings that a case-insensitive folder reads as one are refused by _same_file (r7 pass 10 A3), and an alias
    that only exists once the first output is written is caught by _write_held."""
    drive, rest = os.path.splitdrive(str(path))
    return os.path.normcase(drive) + rest


def _same_file(a: Path, b: Path) -> bool:
    """True when the RESOLVED paths a and b name one file: the same identity (one spelling, a symlink, an 8.3 alias, present or absent)
    or, when both exist, one file on disk (a hard link; r2 A5)."""
    if _identity(a) == _identity(b):
        return True
    try:
        return os.path.samefile(a, b)
    except OSError:
        pass
    # (r7 pass 10 A3) neither exists: nothing read-only tells a case-sensitive folder from a case-insensitive one (the Windows default,
    # which reads Roadmap.md and roadmap.md as one file), so two such names are one here; no roadmap pair needs names that differ only in
    # case. When either exists, realpath's on-disk case and samefile above decide.
    return not os.path.lexists(a) and not os.path.lexists(b) and os.path.normcase(str(a)) == os.path.normcase(str(b))


def _name_problem(path: Path) -> str:
    """'' when `path` is a plain file name the renderer may write, else why not (r3 A3, A10; pass 4 A9). A ':' past the drive names an
    NTFS stream (roadmap.md::$DATA is roadmap.md itself, under a spelling no identity check reads), a control character breaks the
    pointer line, and a name that is not UTF-8 (a POSIX byte name read as a lone surrogate) has no link text; none is a roadmap's name."""
    rest = str(path)[len(path.drive):]
    if ":" in rest:
        return "holds ':' (an NTFS stream name)"
    if any(ord(c) < 32 or c == "\x7f" for c in str(path)):
        return "holds a control character"
    try:
        str(path).encode("utf-8")
    except UnicodeEncodeError:
        return "is not valid UTF-8"
    return ""


_WIN32_DEVICES = frozenset(["CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"] + ["%s%s" % (p, d) for p in ("COM", "LPT")
                                                                                 for d in "123456789¹²³"])


def _reserved(path: Path) -> bool:
    """True on Windows when a name in `path` is one Win32 reads as another file or as a device (r6 pass 8 A4, A5): 'roadmap.md.' and
    'roadmap.md ' are roadmap.md, and 'NUL.md' is the NUL device; no roadmap's name is any of these. The rules are the ones
    os.path.isreserved holds (Python 3.13+), written out so that Python 3.12 applies them too (r6 pass 9 A5). Only the names that survive
    lexical reduction count (r6 pass 9 A4: 'docs\\discard.\\..\\roadmap.md' is docs\\roadmap.md). Elsewhere nothing is reserved here."""
    if os.name != "nt":
        return False
    text = os.path.normpath(str(path))
    for prefix in ("\\\\?\\UNC\\", "\\\\?\\"):
        if text.startswith(prefix):
            text = text[len(prefix):]
            break
    rest = text[len(os.path.splitdrive(text)[0]):]
    for name in rest.replace("/", "\\").split("\\"):
        if not name or name in (".", ".."):
            continue
        if name[-1] in ". " or set('"*<>?|').intersection(name):
            return True
        if name.partition(".")[0].rstrip(" ").upper() in _WIN32_DEVICES:
            return True
    return False


def _prefix_problem(resolved: Path) -> str:
    """'' unless the RESOLVED path still carries a Windows extended-length drive or UNC prefix (r3 pass 6 A4). _resolve drops it
    wherever the plain spelling names the same file, so one that stays means Win32 reads the name as another file (a '.' or ' ' at the
    end of a name, a device name): no roadmap's name, and _link would read the two forms as two volumes."""
    text = str(resolved)
    if text.startswith("\\\\?\\UNC\\") or (text.startswith("\\\\?\\") and text[5:6] == ":"):
        return "is a name Win32 reads as another file without its \\\\?\\ prefix (a '.' or ' ' at a name's end, or a device name)"
    return ""


def _target_problem(resolved: Path) -> str:
    """'' when the RESOLVED output is absent or a regular file, else why it is not one (pass 4 A10): a device (NUL, /dev/null) or a FIFO
    keeps no rendered bytes, and a FIFO with no reader blocks the first read."""
    if str(resolved).startswith("\\\\.\\"):
        return "is a device"
    # (r7 pass 11 A3) ONE metadata probe classifies it: lexists then isfile read a file removed between the two as 'not a regular file'
    # (exit 2 under --check, where a missing output is status 1). A probe that is refused raises: main() says it cannot be read.
    try:
        st = os.stat(resolved)
    except (FileNotFoundError, NotADirectoryError):
        return ""
    return "" if stat.S_ISREG(st.st_mode) else "is not a regular file"


def _compare(target: Path, before: "bytes | None") -> str:
    """'same' when `target` holds exactly `before` (is absent when before is None), 'differs' when it observably does not, 'unknown' when
    it cannot be read (pass 4 A6: an unreadable file is neither reported unchanged nor CHANGED). Absence is read from lstat, which tells
    'not there' (FileNotFoundError) from 'cannot look' (any other error), where os.path.lexists reads both as absent."""
    if before is None:
        try:
            _stat_output(target, follow=False)   # (r9 pass 15 A2 sibling) through the held folder
        except FileNotFoundError:
            return "same"
        except OSError:
            return "unknown"
        return "differs"
    try:
        now = _read_output(target)   # (r9 pass 15 A2, A4) through the held folder; a FIFO or device is unreadable, never waited on
    except FileNotFoundError:
        return "same" if before is None else "differs"
    except OSError:
        return "unknown"
    return "same" if now == before else "differs"


def _this_run_wrote(target: Path, data: bytes, ident: "tuple | None" = None) -> "bool | None":
    """True when `target` holds exactly this run's bytes; False when it is absent or holds any other bytes, which another writer put
    there (pass 4 A5): those are left as they are; None when it cannot be read, so nothing proves the bytes are this run's (r7 pass 10
    A1: an editor's file that denied reads was restored over or removed): the rollback leaves it too, and names it UNVERIFIED. Every
    write is _put (a temp file, then os.replace), so a file this run wrote holds all of its bytes or none; a prefix of them is another
    writer's complete file (r7 pass 9 A3: an editor's b'# MLV-App product roadmap\\n' was restored over, or deleted when the main file
    was new). (r9 pass 15 A1) `ident` is the (st_dev, st_ino) _put installed: another file holding the same bytes (an editor's copy of a
    saved render) is not this run's. An inode number of 0 (a file system without one) leaves the byte comparison alone."""
    if ident is not None and ident[1]:
        try:
            st = _stat_output(target)   # (r9 pass 15 A2 sibling) through the held folder
        except FileNotFoundError:
            return False
        except OSError:
            return None
        if (st.st_dev, st.st_ino) != tuple(ident):
            return False
    try:
        now = _read_output(target)   # (r9 pass 15 A2, A4)
    except FileNotFoundError:
        return False
    except OSError:
        return None
    return now == data


class _Collision(OSError):
    """Two outputs turned out to be one file only once the first was written (an 8.3 alias, a case-insensitive name; pass 4 A3), or an
    output turned out to be the queue file (a hard link made after main()'s checks; r3 pass 6 A1)."""


def _is_read_file(target: Path, read_id: "tuple | None") -> bool:
    """True when `target` is now the file whose bytes _load read (r7 pass 11 A1): `read_id` is that file's (st_dev, st_ino), taken from
    the open handle, so a publisher that points the --card-queue name at another snapshot after the load cannot unprotect it. An inode
    number of 0 (a file system without one) proves nothing and matches nothing."""
    if not read_id or not read_id[1]:
        return False
    try:
        st = os.stat(target)
    except OSError:   # absent or unreadable: not the file that was read
        return False
    return (st.st_dev, st.st_ino) == tuple(read_id)


def _is_queue(target: Path, queue: "Path | None") -> bool:
    """True when the RESOLVED output `target` is now the queue file on disk (r3 pass 6 A1): checked right before each write and each
    restore, because main()'s identity checks ran before the backups and the first write. Each caller checks _is_read_file first (r7
    pass 11 A1: the file the run read the queue from). `queue` may be a tuple of paths (r8 pass 12 A2: the resolved file read and the
    --card-queue name, whose target is followed again here); True when the output is any of them."""
    for one in (queue if isinstance(queue, (tuple, list)) else (queue,)):
        if one is None:
            continue
        try:
            if os.path.samefile(target, one):
                return True
        except OSError:   # either one absent or unreadable: no file on disk is both
            pass
    return False


class _FolderMoved(OSError):
    """An output's folder is no longer the folder main()'s checks saw (r7 pass 11 A2): renamed away, or now a link or a junction."""


_ABSENT = ("absent",)   # (r9 pass 14 A2) a folder the checks saw absent: told apart from None, an identity that could not be read


def _folder_id(folder: "str | Path") -> "tuple | None":
    """(st_dev, st_ino) of the folder `folder` names now, or None when it cannot be read (the hold then checks only that it is a folder
    and no link)."""
    try:
        st = os.stat(folder)
    except OSError:
        return None
    return (st.st_dev, st.st_ino)


def _folder_seen(folder: "str | Path") -> "tuple | None":
    """main()'s sample of an output folder: its identity, _ABSENT when nothing is there (r9 pass 14 A2), or None when it cannot be read."""
    try:
        st = os.stat(folder)
    except (FileNotFoundError, NotADirectoryError):
        return _ABSENT
    except OSError:
        return None
    return (st.st_dev, st.st_ino)


def _open_folder(folder: str) -> int:
    """A file descriptor on the folder itself, never through a link or junction at its last name. On Windows it is opened with list
    access and without delete sharing, so while it is open the folder cannot be renamed or removed, and NTFS refuses to rename any folder
    above it (a folder with an open handle below it): the path that names it cannot be pointed elsewhere. POSIX has no such hold."""
    if os.name != "nt":   # (r8 pass 12 A3) O_PATH (Linux) needs no read permission on the folder: a mode 0300 folder opens
        return os.open(folder, getattr(os, "O_PATH", os.O_RDONLY) | getattr(os, "O_DIRECTORY", 0) | getattr(os, "O_NOFOLLOW", 0))
    import ctypes
    import msvcrt
    from ctypes import wintypes
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    create = kernel32.CreateFileW
    create.restype = wintypes.HANDLE
    create.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    # FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES; FILE_SHARE_READ | FILE_SHARE_WRITE (no FILE_SHARE_DELETE); OPEN_EXISTING;
    # FILE_FLAG_BACKUP_SEMANTICS (a folder) | FILE_FLAG_OPEN_REPARSE_POINT (a junction or link is opened as itself, not followed)
    # (r8 pass 12 A3) a folder without list access is tried with traverse access (FILE_TRAVERSE also takes part in sharing checks)
    for access in (0x1 | 0x80, 0x20 | 0x80):
        handle = create(folder, access, 0x1 | 0x2, None, 3, 0x02000000 | 0x00200000, None)
        if handle is not None and handle != ctypes.c_void_p(-1).value:
            break
        error = ctypes.get_last_error()
        if error != 5:   # only ERROR_ACCESS_DENIED is worth the second access mask
            break
    if handle is None or handle == ctypes.c_void_p(-1).value:
        raise ctypes.WinError(error)
    try:
        return msvcrt.open_osfhandle(handle, os.O_RDONLY)
    except OSError:
        kernel32.CloseHandle(wintypes.HANDLE(handle))
        raise


class _FolderHold:
    """Every output folder held open for a whole write or --check (r7 pass 11 A2): a junction rotation of an output's folder after main()'s
    checks made _put write the same spelling through the new folder (replacing another file there) and the read-back follow it. On
    entry each folder is opened as itself and refused unless it is still the folder the checks saw (same identity, a folder, no link or
    junction); on Windows the open handle then keeps every folder on the path from being renamed or removed until the hold ends. still()
    re-checks one output's folder right before each write, restore and read-back (on POSIX it narrows the window the hold cannot close).
    (r8 pass 12 A3, A5) A folder the run may not open (no list or traverse access) is checked by identity and not held; an absent one is
    not a failure (its outputs are missing), and still() refuses it once anything appears there. (r9 pass 14 A2) A folder the checks saw
    ABSENT (_ABSENT, not None: None is an identity that could not be read) is refused when it exists at the hold. (r9 pass 14 A3) main()
    takes the hold on --out's folder before it reads the main file's pointer, and add()s the other output's folder once it is checked."""

    def __init__(self, folders: dict, write: bool = False) -> None:
        self.held = []   # (folder, fd or None, identity or None)
        self.write = write
        _HOLDS.append(self)   # (r10) every output read (_read_output, _stat_output) goes through the folder this hold has open
        try:
            for folder, expected in folders.items():
                self.add(folder, expected)
        except BaseException:
            self.close()
            raise

    def add(self, folder: str, expected: "tuple | None") -> None:
        """Hold `folder` too (a no-op when it is already held), refused unless it is still the folder the checks saw. The caller closes
        the hold when this raises."""
        if any(held == folder for held, _fd, _ident in self.held):
            return
        absent = expected == _ABSENT
        try:
            fd = _open_folder(folder)
        except (FileNotFoundError, NotADirectoryError):   # (r8 pass 12 A5) absent: its outputs are missing, not a hold failure
            if expected is not None and not absent:
                raise _FolderMoved("the folder %s changed since the check (it is gone)" % folder)
            if self.write:   # (r8 pass 13 A4) a write refuses it: mkstemp cannot stage there, and one made later is not the checked one
                raise _FolderMoved("the folder %s does not exist" % folder)
            self.held.append((folder, None, None))   # still() refuses it if it appears (a junction made in its place)
            return
        except OSError:   # (r8 pass 12 A3) a folder the run may not open (POSIX mode 0300): checked by identity, not held
            st = os.lstat(folder)
            if absent or stat.S_ISLNK(st.st_mode) or getattr(st, "st_file_attributes", 0) & 0x400 or not stat.S_ISDIR(st.st_mode) or (
                    expected is not None and (st.st_dev, st.st_ino) != tuple(expected)):
                raise _FolderMoved("the folder %s changed since the check (it appeared, was renamed away, or is now a link or junction)"
                                   % folder)
            self.held.append((folder, None, (st.st_dev, st.st_ino)))
            return
        self.held.append((folder, fd, None))
        st = os.fstat(fd)
        ident = (st.st_dev, st.st_ino)
        if (absent or getattr(st, "st_file_attributes", 0) & 0x400 or not stat.S_ISDIR(st.st_mode)
                or (expected is not None and ident != tuple(expected))):   # (r9 pass 14 A2) absent at the checks: one made since is refused
            raise _FolderMoved("the folder %s changed since the check (it appeared, was renamed away, or is now a link or junction)"
                               % folder)
        self.held[-1] = (folder, fd, ident)

    def _fd(self, folder: str) -> "int | None":
        """The held descriptor of `folder` when a read may go through it (POSIX openat/fstatat; on Windows the hold already blocks a
        rotation and os.open takes no dir_fd), else None."""
        if os.name == "nt" or os.open not in os.supports_dir_fd or os.stat not in os.supports_dir_fd:
            return None
        return next((fd for held, fd, _ident in self.held if held == folder and fd is not None), None)

    def read_bytes(self, target: Path) -> bytes:
        """`target`'s bytes through the held folder (r9 pass 14 A3): _read_output, which this hold serves while it is open."""
        return _read_output(target)

    def stat(self, target: Path) -> os.stat_result:
        """os.stat of `target`, through the held folder when POSIX allows it (r9 pass 14 A3), else by its path."""
        return _stat_output(target)

    def still(self, target: Path) -> None:
        folder = str(target.parent)
        for held, _fd, ident in self.held:
            if held == folder and _folder_id(held) != ident:
                raise _FolderMoved("the folder %s changed since the check (renamed away, or now a link or junction)" % folder)

    def close(self) -> None:
        if self in _HOLDS:
            _HOLDS.remove(self)
        while self.held:
            fd = self.held.pop()[1]
            if fd is None:
                continue
            try:
                os.close(fd)
            except OSError:
                pass


_HOLDS = []   # (r10) the _FolderHolds open now, newest last


class _NotRegular(OSError):
    """An output name that is not a regular file when it is read (r9 pass 15 A4: a FIFO or a device made there after the probe)."""


def _held_dir_fd(folder: str) -> "int | None":
    """The descriptor an open _FolderHold has on `folder` when a read may go through it (POSIX openat/fstatat), else None."""
    for hold in reversed(_HOLDS):
        fd = hold._fd(folder)
        if fd is not None:
            return fd
    return None


def _held_entry(folder: str) -> "tuple | None":
    """(fd or None, identity or None) of the newest open _FolderHold entry for `folder`, or None when no open hold has it."""
    for hold in reversed(_HOLDS):
        for held, fd, ident in hold.held:
            if held == folder:
                return fd, ident
    return None


def _sample_folder(target: Path, ident: tuple) -> None:
    if _folder_id(target.parent) != tuple(ident):
        raise _FolderMoved("the folder %s changed since the check (renamed away, or now a link or junction)" % target.parent)


def _unheld_guard(target: Path) -> "tuple | None":
    """(r10 pass 16 A1) For an output whose folder an open hold has WITHOUT a descriptor: a folder absent at the hold (no descriptor,
    no identity) holds no output, so FileNotFoundError, never a read of a folder published for the read and withdrawn before still();
    a folder the run could not open (identity only) returns its identity, sampled before the access and again after it (_FolderMoved
    when either differs). Documented limit: with no descriptor, a folder rotated in after the first sample and back before the second
    is not seen; a folder held with a descriptor has no such window. None when the folder is held with a descriptor or not held."""
    entry = _held_entry(str(target.parent))
    if entry is None or entry[0] is not None:
        return None
    if entry[1] is None:
        raise FileNotFoundError(errno.ENOENT, "its folder was absent when the run held it", str(target))
    _sample_folder(target, entry[1])
    return entry[1]


def _still_held(target: Path) -> None:
    """(r10 pass 16 A2) still() of every open hold on `target`'s folder: _put calls it right before the install, after its compare of
    the live entry, so a folder rotated in after the caller's still() is refused before its file is replaced."""
    for hold in list(_HOLDS):
        hold.still(target)


def _read_output(target: Path, through_hold: bool = True, mode: "list | None" = None) -> bytes:
    """`target`'s bytes, the one way this module reads an output (r9 pass 15 A2, A4). On POSIX the name is opened through the folder
    an open _FolderHold holds (openat on its descriptor), so a folder rotated in for the read and rotated back before still() is never
    read; elsewhere by its path (on Windows the hold already blocks the rotation). The open is non-blocking and the opened file must be
    a regular file (fstat): a FIFO with no writer made at the name after the probe is refused as _NotRegular, an OSError the callers
    report as unreadable, never a read that waits for a writer. A FileNotFoundError still means absent. (r10 pass 16 A1) A folder held
    without a descriptor: see _unheld_guard. (r10 pass 16 A2) `through_hold=False` reads the live entry by its path (non-blocking,
    regular files only): _put compares the very entry its replace acts on. (r11 pass 17 A2) `mode`, when given, receives the permission
    bits of the opened file, so they belong to the file whose bytes are returned."""
    flags = os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_NOCTTY", 0)
    ident = _unheld_guard(target) if through_hold else None
    fd = _held_dir_fd(str(target.parent)) if through_hold else None
    handle = os.open(target, flags) if fd is None else os.open(target.name, flags, dir_fd=fd)
    try:
        if ident is not None:
            _sample_folder(target, ident)
        bits = os.fstat(handle).st_mode
        if not stat.S_ISREG(bits):
            raise _NotRegular(errno.EINVAL, "is not a regular file (a FIFO or a device?)", str(target))
        if mode is not None:
            mode.append(stat.S_IMODE(bits))
        chunks = []
        while True:
            chunk = os.read(handle, 1 << 20)
            if not chunk:
                return b"".join(chunks)
            chunks.append(chunk)
    finally:
        os.close(handle)


def _stat_output(target: Path, follow: bool = True) -> os.stat_result:
    """os.stat (os.lstat when not `follow`) of an output, through the folder an open _FolderHold holds when POSIX allows it (r9 pass 15
    A2 sibling), else by its path. (r10 pass 16 A1) A folder held without a descriptor: see _unheld_guard."""
    ident = _unheld_guard(target)
    fd = _held_dir_fd(str(target.parent))
    if fd is None or (not follow and os.stat not in os.supports_follow_symlinks):
        st = os.stat(target) if follow else os.lstat(target)
        if ident is not None:
            _sample_folder(target, ident)
        return st
    return os.stat(target.name, dir_fd=fd, follow_symlinks=follow)


def _output_folders(files: list, folders: "dict | None") -> dict:
    """{folder of each resolved output: the identity main()'s checks saw, or None when unknown}."""
    folders = folders or {}
    return {str(resolved.parent): folders.get(str(resolved.parent)) for _shown, resolved, _text in files}


def _name_too_long(exc: OSError) -> bool:
    """True when `exc` says a name or path is longer, or a name is otherwise invalid, for the file system (r8 pass 13 A1, A5):
    ENAMETOOLONG on POSIX; ERROR_INVALID_NAME (123: a component past 255 characters) or ERROR_FILENAME_EXCED_RANGE (206) on Windows."""
    return exc.errno == errno.ENAMETOOLONG or getattr(exc, "winerror", None) in (123, 206)


def _remove(name: "str | Path") -> None:
    """Unlink `name`, a file this run made, clearing its read-only bit first (r5 opus DC-07): Windows refuses to delete a read-only file
    (DeleteFileW, ERROR_ACCESS_DENIED), and this run makes read-only files itself: _put copies a read-only output's mode onto its temp
    file, and gives a new file 0o666 & ~umask. A missing file raises FileNotFoundError, as os.unlink does."""
    try:
        os.chmod(name, stat.S_IMODE(os.stat(name).st_mode) | stat.S_IWRITE)
    except OSError:
        pass   # the unlink below reports the real failure
    os.unlink(name)


_ANY = object()   # _put's default `expect`: replace whatever the name holds


def _new_mode() -> int:
    """The mode a new output gets: 0o666 less the process umask (open(2)'s default)."""
    umask = os.umask(0)
    os.umask(umask)
    return 0o666 & ~umask


def _reads_any_mode() -> bool:
    """True when this process reads its own files whatever their mode bits: on Windows (the owner is always granted read) and as root."""
    return os.name == "nt" or (hasattr(os, "geteuid") and os.geteuid() == 0)


def _unreadable_mode(mode: int) -> bool:
    """True when a file this run installs with `mode` could not be read back by this run, its owner: no owner read bit. (r10 pass 16 A3)
    A new output under umask 0444 (mode 0222); (r11 pass 17 A1) another user's output, mode 0040, read through its group until now."""
    return not mode & stat.S_IRUSR and not _reads_any_mode()


class _Changed(OSError):
    """An output another writer made or changed while this run staged its bytes (r9 pass 14 A1): it is kept, and the write refuses."""


def _install_new(name: str, target: Path) -> None:
    """Give the staged temp file `name` the name `target` only if nothing has that name (r9 pass 14 A1): os.rename refuses an existing
    name on Windows, os.link does on POSIX (the temp is then unlinked). A file system with no hard links falls back to os.replace after
    a last absence check."""
    if os.name == "nt":
        try:
            os.rename(name, target)
        except FileExistsError:
            raise _Changed("%s was made by another writer while this run staged its bytes; it is kept as that writer left it" % target)
        return
    try:
        os.link(name, target)
    except FileExistsError:
        raise _Changed("%s was made by another writer while this run staged its bytes; it is kept as that writer left it" % target)
    except OSError as exc:
        if exc.errno not in (errno.EPERM, errno.ENOTSUP, errno.EOPNOTSUPP, errno.EXDEV, errno.EMLINK):
            raise
        if os.path.lexists(target):
            raise _Changed("%s was made by another writer while this run staged its bytes; it is kept as that writer left it" % target)
        os.replace(name, target)
        return
    try:   # (r9 pass 15 A3) a plain unlink: _remove would set the write bit on the inode the output now names (umask 0222 gave 0444)
        os.unlink(name)
    except OSError as exc:   # the target is installed; only the second name of its bytes is left (r6 pass 8 A3: never silently)
        print("render_roadmap: warning: could not remove the temp file %s (%s); delete it by hand" % (name, exc), file=sys.stderr)


def _put(target: Path, data: bytes, expect: object = _ANY, done: "list | None" = None) -> None:
    """Make `target` hold exactly `data` by replacing the directory ENTRY, never by writing through the file the name points at (r4 pass 7
    A1): `data` goes to a new temp file created exclusively (mkstemp: O_CREAT|O_EXCL) in target's own folder, is fsynced, and os.replace
    swaps the name. A check of the name followed by an open of the name always leaves a window; a rename has none to exploit, because
    whatever inode the old name reached (a hard link to the --card-queue file made a moment ago, say) is not written. The temp file is
    removed on every failure path, its read-only bit cleared first (r5 opus DC-07: a read-only output on Windows fails the replace, exit
    2 with the old bytes, and its read-only temp used to be left behind). The old file's permission bits are kept, taken from the very
    file whose bytes are compared, and refused when they would leave this run unable to read its own file back; a new file gets the
    process's default, never the bits of an entry seen in passing (r11 pass 17 A1, A2).
    (r9 pass 14 A1) `expect` is what the name must hold when the temp is installed: None (absent) installs without
    replacing, so a file another writer made there meanwhile (a queue publisher's new snapshot) is kept and the install refuses; bytes
    are compared right before the replace, so a file another writer changed during the staging is kept and the replace refuses. Limit:
    no file system offers a compare-and-swap of a directory entry, so a change made between that compare and the replace (microseconds)
    is not seen; one writer per output (the hub) is the rule that covers it. (r9 pass 15 A1) `done`, when given, receives the installed
    file's (st_dev, st_ino) the moment the name is this run's file: the rollback restores or removes only that file, never another
    writer's copy of the same bytes."""
    mode = _new_mode()
    if expect is _ANY:
        try:
            mode = stat.S_IMODE(os.stat(target).st_mode)
        except OSError:
            pass
    try:
        fd, name = tempfile.mkstemp(dir=str(target.parent), prefix=".render_roadmap-", suffix=".tmp")
    except OSError as exc:   # (r8 pass 13 A5) the 28-byte temp name passes the path limit where the output's own name did not
        if not _name_too_long(exc):
            raise
        # the shortest name mkstemp makes: '.' and 8 random characters (9 bytes). Documented limit: an output name shorter than 9 bytes
        # in a folder whose path is within 10 bytes of the system limit still cannot be staged, and is refused (exit 2, nothing changed).
        fd, name = tempfile.mkstemp(dir=str(target.parent), prefix=".", suffix="")
    try:
        try:
            view = memoryview(data)
            while view:
                view = view[os.write(fd, view):]
            os.fsync(fd)
            staged = os.fstat(fd)
        finally:
            os.close(fd)
        if expect is not _ANY and expect is not None:
            bits = []
            try:   # (r10 pass 16 A2) the live entry the replace acts on (not the held folder's), read without blocking (pass 15 A4)
                now = _read_output(target, False, bits)   # through_hold=False
            except FileNotFoundError:
                now = None
            if now != expect:
                raise _Changed("%s was changed by another writer while this run staged its bytes; it is kept as that writer left it"
                               % target)
            mode = bits[0]   # (r11 pass 17 A2) the compared file's own bits, not those of an entry a separate stat saw
            if _unreadable_mode(mode):   # (r11 pass 17 A1) changed since the backup, which refuses it before any write
                raise PermissionError(errno.EACCES, "its mode %03o gives this run's replacement no owner read bit" % mode, str(target))
        try:
            os.chmod(name, mode)
        except OSError:
            pass   # the permission bits are a courtesy; the bytes are the contract
        _still_held(target)   # (r10 pass 16 A2) the live folder is still the held one right before the install
        if expect is None:
            _install_new(name, target)
        else:
            os.replace(name, target)
        if done is not None:   # (r9 pass 15 A1) a rename and a hard link keep the staged file's identity
            done.append((staged.st_dev, staged.st_ino))
    except BaseException:
        try:
            _remove(name)   # (DC-07) the temp may carry a read-only output's mode
        except OSError as exc:   # (r6 pass 8 A3) another process holds it without delete sharing: say so, never leave it silently
            print("render_roadmap: warning: could not remove the temp file %s (%s); delete it by hand" % (name, exc), file=sys.stderr)
        raise


def _write_all(files: list, queue: "Path | None" = None, read_id: "tuple | None" = None, folders: "dict | None" = None,
               hold: "_FolderHold | None" = None) -> None:
    """Write every (shown path, resolved path, text), or leave every file as it was (r2 A6; pass 2 A1-A3, A6, A8; r3 A4-A7; pass 4 A2,
    A3, A6, A7). Each write and each restore is _put (r4 pass 7 A1): the directory entry is replaced, so a hard link to another file, the
    queue included, is never written through (and another hard link to an output keeps the old bytes). The paths are main()'s resolved
    ones, so the old bytes, the write and the restore act on the file behind a symbolic link: a
    dangling link's new target is removed on failure and the link itself is never unlinked. Before each write the file is checked against
    the outputs already written (an alias that only exists once they do) and against the `queue` file (resolved; r3 pass 6 A1), and a
    restore never writes into the queue either. When a write fails, or the run is interrupted, every file the
    run attempted is compared with its old bytes and restored where it differs (removed when it did not exist). The message names the
    files whose bytes still differ (CHANGED) and those that cannot be read back (UNVERIFIED). SIGINT is held while restoring, so a second
    interrupt neither skips a restore nor the message; it is re-raised after them. After a clean write both files are read back: a writer
    that changed either one makes this run exit 2. One board writer renders the pair (the hub); the digest in the main file's pointer
    (parked_digest) is what lets the parity test and --check refuse any committed pair that was not written together."""
    # (pass 5 A7) SIGINT is held for the whole write, not from inside the rollback: an interrupt at the handler's installation or at the
    # final read-back escaped with the files half restored. A held Ctrl+C is raised once the pair is written in full or restored.
    deferred = []
    try:
        held = signal.signal(signal.SIGINT, lambda _signum, _frame: deferred.append(KeyboardInterrupt()))
    except (ValueError, OSError, AttributeError):   # not the main thread: nothing to hold
        held = None
    left = False
    try:
        left = _write_held(files, deferred, queue, read_id, folders, hold)
    except SystemExit:   # (r6 pass 9 A2) _die printed the state; a held Ctrl+C still wins over its exit 2, as it does everywhere else
        if not deferred:
            raise
        left = True
    finally:
        if held is not None:
            signal.signal(signal.SIGINT, held)
    if deferred:
        print("render_roadmap: interrupted; " + ("not every output is confirmed written in full or restored (see the line above)" if left
              else "every output was written in full or restored before stopping"), file=sys.stderr)
        raise deferred[0]


def _write_held(files: list, deferred: list, queue: "Path | None" = None, read_id: "tuple | None" = None,
                folders: "dict | None" = None, hold: "_FolderHold | None" = None) -> bool:
    """_write_all's body, run while SIGINT is held (`deferred` collects the held interrupts), inside a _FolderHold on every output folder
    (r7 pass 11 A2; `folders` maps each to the identity main()'s checks saw). Returns True when, under a held interrupt, the rollback left
    a file CHANGED or UNVERIFIED (so _write_all does not claim every output was restored). (r9 pass 14 A3) main() passes the hold it
    took on --out's folder before reading the pointer; every other output folder is added to it, and main() closes it."""
    names = ", ".join(str(shown) for shown, _r, _t in files)
    own = hold is None
    try:
        if own:
            hold = _FolderHold(_output_folders(files, folders), write=True)
        else:
            for folder, expected in _output_folders(files, folders).items():
                hold.add(folder, expected)
    except OSError as exc:
        _die("could not hold the folders of %s (%s); no output file was changed" % (names, exc))
    try:
        return _write_in_hold(files, deferred, queue, read_id, hold, names)
    finally:
        if own:
            hold.close()


def _written_check(files: list, written: list, queues: tuple, read_id: "tuple | None", hold: "_FolderHold") -> None:
    """Raise, inside _write_in_hold's rollback, when an output already written is now the --card-queue file (the file read, or what the
    name reaches; r8 pass 13 A2: a publisher switched the name to the output while _put fsynced, after the pre-write check) or sits in a
    folder that is no longer the checked one (r8 pass 13 A4)."""
    for i, (target, _data) in enumerate(written):
        if _is_read_file(target, read_id) or _is_queue(target, queues):
            raise _Collision("%s became the --card-queue file %s while it was written" % (files[i][0], queues[-1]))
        hold.still(target)


def _write_in_hold(files: list, deferred: list, queue: "Path | None", read_id: "tuple | None", hold: "_FolderHold", names: str) -> bool:
    """_write_held's body, run while every output folder is held. `queue` is one path or a tuple of them (r8 pass 12 A2: the resolved
    file read and the --card-queue name, whose target _is_queue follows again before each write and restore)."""
    queues = tuple(queue) if isinstance(queue, (tuple, list)) else (queue,)
    targets =[(resolved, text.encode("utf-8")) for _shown, resolved, text in files]
    old = []
    for (target, _data), (shown, _r, _t) in zip(targets, files):
        bits = []
        try:
            hold.still(target)
            old.append(_read_output(target, True, bits))   # (r9 pass 15 A4) a FIFO made here after the probe is refused, never waited on
        except FileNotFoundError:
            old.append(None)
        except OSError as exc:
            _die("could not read %s before writing (%s); no output file was changed" % (names, exc))
        if bits and _unreadable_mode(bits[0]):   # (r11 pass 17 A1) refused before any write, like the umask below
            _die("%s has mode %03o; this run's replacement would keep it and, with no owner read bit, could not be read back to confirm "
                 "the pair; give it the owner read bit (chmod u+r); no output file was changed" % (shown, bits[0]))
    if any(before is None for before in old) and _unreadable_mode(_new_mode()):   # (r10 pass 16 A3) refused before any write
        _die("the umask gives a new output mode %03o, which this run cannot read back to confirm the pair; set a umask that keeps the "
             "owner read bit; no output file was changed" % _new_mode())
    attempted = 0
    installed = {}   # (r9 pass 15 A1) slot -> [the (st_dev, st_ino) _put installed], empty when the install never happened
    try:
        for i, (target, data) in enumerate(targets):
            for earlier, _d in targets[:i]:
                try:
                    alias = os.path.samefile(earlier, target)
                except OSError:
                    alias = False
                if alias:
                    raise _Collision("%s and %s are one file" % (files[i - 1][0], files[i][0]))
            # (r3 pass 6 A1) a hard link to the queue made after main()'s checks; (r7 pass 11 A1) or the file the queue was read from
            if _is_read_file(target, read_id) or _is_queue(target, queues):
                raise _Collision("%s is the --card-queue file %s" % (files[i][0], queues[-1]))
            hold.still(target)
            attempted += 1   # before the write: a write that failed halfway is restored too; one that never opened compares 'same'
            installed[i] = []   # (r9 pass 15 A1) _put puts the installed file's identity here once the name is this run's file
            _put(target, data, old[i], installed[i])   # (r9 pass 14 A1) installed only over what the backup read: nothing, or those bytes
            _written_check(files, targets[:i + 1], queues, read_id, hold)
        # (r8 pass 13 A2, A4) after the last write every output is checked again INSIDE the rollback: the queue name switched to an output
        # while it was staged, or an output folder that changed, undoes the writes (it used to exit at the read-back with the files left)
        _written_check(files, targets, queues, read_id, hold)
    except BaseException as exc:
        interrupts = [] if isinstance(exc, OSError) else [exc]   # an interrupt the handler could not hold (not the main thread)
        changed, unverified, foreign = [], [], []
        for i in reversed(range(attempted)):
            try:   # (r7 pass 11 A2) a restore never acts, nor reads, through a folder that is no longer the checked one
                hold.still(targets[i][0])
            except OSError:
                unverified.append(str(files[i][0]))
                continue
            try:
                target, before = targets[i][0], old[i]
                was = _compare(target, before)
                if was != "same":
                    # (r8 pass 13 A2) only this run's exact bytes are restored over, the queue name's target included: a queue name
                    # switched to an output while it was written reaches this run's Markdown, and the restore puts the snapshot back
                    # (a new entry, never written through). The queue's own bytes are never this run's, so they are never touched.
                    # (r9 pass 15 A1) a slot whose install never happened holds no file of this run's, whatever its bytes; one that
                    # did is this run's only while the name still reaches the installed file (an editor's copy of the bytes is not)
                    ident = (installed.get(i) or [None])[0]
                    if ident is None:   # never installed: unreadable stays UNVERIFIED (r3 pass 4 A6), other bytes are another writer's
                        mine = None if was == "unknown" else False
                    else:
                        mine = _this_run_wrote(target, targets[i][1], ident)
                    if mine is None:   # (r7 pass 10 A1) unreadable: not proven this run's, so never restored over or removed
                        unverified.append(str(files[i][0]))
                        continue
                    if not mine:   # another writer's bytes, or the queue (A1): never overwritten with a backup
                        foreign.append(str(files[i][0]))
                        continue
                    if before is None:
                        try:
                            _remove(target)   # (DC-07) this run's new file: read-only when the umask drops the write bit
                        except FileNotFoundError:
                            pass
                    else:
                        _put(target, before, targets[i][1])   # (r9 pass 14 A1) only over this run's exact bytes, as just read
            except BaseException as again:   # an OSError, or an interrupt the handler did not hold: the others are still restored
                if not isinstance(again, OSError):
                    interrupts.append(again)
            try:
                state = _compare(targets[i][0], old[i])
            except BaseException as again:
                interrupts.append(again)
                state = "unknown"
            if state == "differs":
                changed.append(str(files[i][0]))
            elif state == "unknown":
                unverified.append(str(files[i][0]))
        why = str(exc) or type(exc).__name__   # a bare KeyboardInterrupt has no text
        if changed or unverified:
            left = (["CHANGED " + ", ".join(changed)] if changed else []) + (
                ["UNVERIFIED (cannot be read back) " + ", ".join(unverified)] if unverified else [])
            message = "could not write %s (%s), and restoring the old bytes failed: %s" % (names, why, "; ".join(left))
        elif foreign:   # (r7 pass 10 A2) a file another writer changed is not 'unchanged': no output holds this run's bytes, that is all
            message = "could not write %s (%s); no output holds this run's bytes" % (names, why)
        else:
            message = "could not write %s (%s); no output file was changed" % (names, why)
        if foreign:
            message += "; left as another writer wrote them (not restored): %s" % ", ".join(foreign)
        if interrupts:
            print("render_roadmap: " + message, file=sys.stderr)
            raise interrupts[0]
        if deferred:   # a held Ctrl+C: the message first, then _write_all raises it
            print("render_roadmap: " + message, file=sys.stderr)
            return bool(changed or unverified or foreign)   # (r7 pass 10 A2) a file left as another writer wrote it is not restored
        _die(message)
    for (target, data), (shown, _r, _t) in zip(targets, files):
        try:   # (r7 pass 11 A2) the read-back never follows a folder that is no longer the checked one
            hold.still(target)
        except OSError as exc:
            _die("%s was written, but %s; the pair cannot be confirmed: run --check" % (shown, exc))
        state = _compare(target, data)
        if state == "unknown":   # (r6 pass 8 A2) unreadable is not changed: every write landed, only the read-back was refused
            _die("%s was written but cannot be read back to confirm it (another process holds it?); run --check to confirm the pair"
                 % shown)
        if state != "same":
            _die("%s changed after this run wrote it (another writer?), so the pair on disk may not be one render; re-run" % shown)
    return False


def _companion_exists(companion: Path, check: bool, hold: "_FolderHold | None" = None, held_as: "Path | None" = None) -> bool:
    """True when the default companion <out stem>-parked<out suffix> is a regular file, False when it is absent (or not a file). A
    metadata probe that is refused is neither (r7 pass 10 A4: Path.is_file raised it out of main() on Python 3.12 and read it as absent
    on 3.14, so --check confirmed the main file alone): --check keeps its comparison status 1, a write refuses (exit 2). (r9 pass 14 A3)
    `held_as` is the same name in --out's resolved folder: main() probes it through the hold on that folder."""
    try:
        return stat.S_ISREG((hold.stat(held_as) if hold is not None and held_as is not None else os.stat(companion)).st_mode)
    except (FileNotFoundError, NotADirectoryError):
        return False
    except OSError as exc:
        if _name_too_long(exc):   # (r8 pass 13 A1) a derived name no file system holds (a 249-character stem): no companion exists
            return False
        if check:
            print("render_roadmap: %s cannot be read (%s); the pair is not confirmed current" % (companion, exc), file=sys.stderr)
            raise SystemExit(1)
        _die("%s cannot be read to tell whether it is the parked file (%s); pass --parked-out; no output file was changed"
             % (companion, exc))


def _pointed_companion(main_resolved: Path, check: bool = False, hold: "_FolderHold | None" = None) -> "Path | None":
    """The parked file an existing split main file points at (pass 4 A1), resolved against its folder, or None when the file is absent
    or holds no pointer line. An unreadable main stops the run: exit 2 when writing, the comparison status 1 under --check. (r9 pass 14
    A3) main() reads it through the hold on its folder."""
    try:
        raw = hold.read_bytes(main_resolved) if hold is not None else _read_output(main_resolved)
        text = raw.decode("utf-8").replace("\r\n", "\n")
    except (FileNotFoundError, UnicodeDecodeError):   # absent, or bytes no render wrote (not UTF-8): no pointer (r4 advisory A3 status)
        return None
    except OSError as exc:   # (pass 5 A3) unreadable is not "no pointer": a split main must never be un-split
        if check:   # (r6 pass 8 A6) --check keeps its comparison status, as it does for an unreadable file named by --parked-out
            print("render_roadmap: %s cannot be read (%s); it is not confirmed current" % (main_resolved, exc), file=sys.stderr)
            raise SystemExit(1)
        _die("cannot read %s to find the parked file it points at (%s); pass --parked-out, or remove it to render a single file; no "
             "output file was changed" % (main_resolved, exc))
    m = POINTER_DEST_RX.search(text)
    return main_resolved.parent / unquote(m.group(1)) if m else None


# the pointer line _main_text writes, read back for its destination (percent-encoded: no space, '(' or ')' in it)
POINTER_DEST_RX = re.compile(r"\n## Parked with reason\n\nListed in \[(?:[^\]\\\n]|\\.)*\]\(([^()\s]+)\), rendered from the same "
                             r"`card-queue\.json` snapshot in the same run \(sha256 [0-9a-f]{64}\)\.\n")


def _stale(path: Path, read_from: Path, text: str) -> str:
    """'' when `read_from` (the resolved `path`) holds `text` (LF or CRLF), else the stderr line saying why it does not. (r9 pass 15 A2)
    It is read through the held folder (main() holds every output folder for --check), so a folder rotated in for this read and rotated
    back before the final still() is never the one read; (A4) a FIFO or device there is 'cannot be read', never waited on."""
    try:
        on_disk = _read_output(read_from).decode("utf-8").replace("\r\n", "\n")
    except FileNotFoundError:
        return "render_roadmap: %s is missing" % path
    except OSError as exc:   # (r6 pass 8 A6) a file another process holds is not missing
        return "render_roadmap: %s cannot be read (%s); it is not confirmed current" % (path, exc)
    except UnicodeDecodeError:   # (r4 advisory A3) bytes that are not UTF-8 differ from the render: a comparison status, not a traceback
        return "render_roadmap: %s is stale (not valid UTF-8); re-run without --check" % path
    if on_disk != text:
        return "render_roadmap: %s is stale; re-run without --check" % path
    return ""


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


def _load(path: Path, read_from: "Path | None" = None, read_id: "list | None" = None) -> dict:
    """The parsed queue `path` (read from `read_from`, its resolved name, when given; messages name `path`). When `read_id` is a list,
    the (st_dev, st_ino) of the file actually read is appended to it, taken from the open handle (r7 pass 11 A1)."""
    try:
        with open(read_from if read_from is not None else path, "rb") as f:
            if read_id is not None:
                st = os.fstat(f.fileno())
                read_id.append((st.st_dev, st.st_ino))
            data = json.loads(f.read().decode("utf-8"))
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
        if not isinstance(r["priority"], int) or isinstance(r["priority"], bool):   # (r3 advisory A12) true is not a priority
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
    ap.add_argument("--parked-out", type=Path,
                    help="write the 'Parked with reason' section to this file and a pointer to it in --out "
                         "(the tracked docs/roadmap.md is rendered with --parked-out docs/roadmap-parked.md). Without it, "
                         "an existing <out stem>-parked<out suffix> beside --out is used, so a split pair stays split")
    ap.add_argument("--check", action="store_true", help="exit 1 when --out (or --parked-out) differs; write nothing")
    ap.add_argument("--drain-line", action="store_true",
                    help="print the one-line drain summary for the board snapshot; write nothing")
    args = ap.parse_args(argv)

    # (r7 pass 11 A1) the queue's name is resolved BEFORE the load and the load reads that resolved file, so the file protected below is
    # the one whose bytes were read; its identity from the open handle is protected too, whatever the name reaches afterwards.
    try:
        queue_r = _resolve(args.card_queue)
    except OSError as exc:   # (r6 pass 8 A5 sibling) the queue's path, resolved like the outputs'
        ap.error("--card-queue %s cannot be resolved (%s)" % (args.card_queue, exc))
    read_ids = []
    data = _load(args.card_queue, queue_r, read_ids)
    read_id = read_ids[0] if read_ids else None
    if args.drain_line:
        print(drain_line(data))
        return 0
    if args.out is None:
        ap.error("--out is required unless --drain-line")
    def checked(flag: str, value: Path) -> Path:
        """value resolved once (pass 4 A2), after its name and its target are checked (r3 A3; pass 4 A9, A10)."""
        if not value.name:   # (r2 pass 2 A7) "--out=" is Path("."): a folder, not a file
            ap.error("%s must name a file" % flag)
        # (r3 A3) an NTFS stream spelling of another output passes no identity check. (r7 pass 10 A5) On Windows the name rules read
        # the lexically reduced name, as Win32 does: 'docs\discard:unused\..\roadmap.md' is docs\roadmap.md. The resolved name is
        # checked below as well, so a POSIX '..' (resolved through the folder) is covered there.
        lexical = Path(os.path.normpath(str(value))) if os.name == "nt" else value
        if _name_problem(lexical):
            ap.error("%s must name a plain file: %r %s" % (flag, str(value), _name_problem(lexical)))
        try:
            resolved = _resolve(value)
        except OSError as exc:   # (r6 pass 8 A5) realpath of a namespace path ('\\?\GLOBALROOT\Device\Null') raises: a typed refusal
            ap.error("%s must name a regular file: %s cannot be resolved (%s)" % (flag, value, exc))
        if _name_problem(resolved):   # (pass 5 A6) a link with a plain name can resolve to a name with no link text
            ap.error("%s must name a plain file: %s resolves to %r, which %s" % (flag, value, str(resolved), _name_problem(resolved)))
        if _prefix_problem(resolved):   # (r3 pass 6 A4) before _link, which reads the kept prefix as another volume
            ap.error("%s must name a plain file: %r %s" % (flag, str(resolved), _prefix_problem(resolved)))
        # (r8 pass 13 A3) the folder's identity is sampled BEFORE the probe and compared after it: a rotation between the probe and a
        # later sample was recorded as the folder the checks saw. (r9 pass 14 A2) An absent folder is sampled as _ABSENT, not None.
        seen = _folder_seen(resolved.parent)
        try:
            problem = _target_problem(resolved)
        except OSError as exc:   # (r7 pass 11 A3) a refused metadata probe is neither missing nor a wrong kind of file
            if args.check:
                print("render_roadmap: %s cannot be read (%s); it is not confirmed current" % (value, exc), file=sys.stderr)
                raise SystemExit(1)
            ap.error("%s must name a regular file: %s cannot be read (%s)" % (flag, value, exc))
        if problem:
            ap.error("%s must name a regular file: %s %s" % (flag, value, problem))
        # (r6 pass 8 A4, A5) last, on the name as given: 'roadmap.md.' resolves to an existing roadmap.md, and 'docs\NUL.md' to a plain path
        if _reserved(value):
            ap.error("%s must name a plain file: %r is a name Win32 reads as another file or a device (a '.' or ' ' at a name's end, "
                     "or a device name such as NUL)" % (flag, str(value)))
        # (r7 pass 11 A2) the folder the checks saw; the write holds it. (r8 pass 12 A1) The FIRST identity a folder shows is kept: a later
        # check that sees another one means the folder was replaced between the two checks, and the run refuses.
        if _folder_seen(resolved.parent) != seen:
            ap.error("%s: the folder %s changed during its check (renamed away or replaced); re-run" % (flag, resolved.parent))
        if str(resolved.parent) in folders and folders[str(resolved.parent)] != seen:
            ap.error("%s: the folder %s changed between the checks of the two outputs (renamed away or replaced); re-run"
                     % (flag, resolved.parent))
        folders.setdefault(str(resolved.parent), seen)
        return resolved

    folders = {}
    out_r = checked("--out", args.out)

    def is_queue(resolved: Path) -> bool:
        """(r2 A5 sibling) the queue it was read from; (r7 pass 11 A1) the file it was read from; (r8 pass 12 A2) and the file the
        --card-queue NAME reaches now, resolved again after the load: a publisher may have pointed it at another snapshot."""
        try:
            queue_now = _resolve(args.card_queue)
        except OSError:
            queue_now = queue_r
        return _same_file(resolved, queue_r) or _same_file(resolved, queue_now) or _is_read_file(resolved, read_id)
    if is_queue(out_r):
        ap.error("--out must name a different file than --card-queue")
    # (r9 pass 14 A3) --out's folder is held BEFORE the main file's pointer is read (and the default companion probed): a folder rotated
    # in for the read and rotated back before a later hold chose the companion through a folder the checks never saw. On Windows the hold
    # blocks the rotation; on POSIX still() after the reads narrows it (the documented limit of the hold).
    try:
        hold = _FolderHold({str(out_r.parent): folders[str(out_r.parent)]}, write=not args.check)
    except OSError as exc:
        if args.check:
            print("render_roadmap: could not hold the folders of the outputs (%s); the pair is not confirmed current" % exc, file=sys.stderr)
            return 1
        _die("could not hold the folder of %s (%s); no output file was changed" % (args.out, exc))
    try:
        return _main_held(args, ap, data, out_r, checked, is_queue, folders, hold, queue_r, read_id)
    finally:
        hold.close()


def _main_held(args, ap, data: dict, out_r: Path, checked, is_queue, folders: dict, hold: "_FolderHold", queue_r: Path,
               read_id: "tuple | None") -> int:
    """main() after --out is checked and its folder held (r9 pass 14 A3): the companion is chosen, checked and added to the hold, then
    the pair is checked or written."""
    parked_out = args.parked_out
    if parked_out is None:   # (r2 A2) a bare --out on a split pair (the old single-file command) re-renders the pair, never un-splits it
        # (pass 4 A1) the main file's own pointer names its companion, wherever it is and whether or not it still exists; a main file with
        # no pointer falls back to <out stem>-parked<out suffix> when that exists
        parked_out = _pointed_companion(out_r, args.check, hold)
        companion = args.out.with_name(args.out.stem + "-parked" + args.out.suffix)
        try:   # (r9 pass 14 A3) the probe goes through the held folder when the companion's folder is --out's resolved one
            held_as = out_r.parent / companion.name if os.path.realpath(str(companion.parent)) == str(out_r.parent) else None
        except (OSError, ValueError):
            held_as = None
        if parked_out is None and _companion_exists(companion, args.check, hold, held_as):
            parked_out = companion
        try:   # (r9 pass 14 A3) the reads above went through the held folder
            hold.still(out_r)
        except OSError as exc:
            if args.check:
                print("render_roadmap: %s; the pair is not confirmed current" % exc, file=sys.stderr)
                return 1
            _die("%s; no output file was changed" % exc)
    if parked_out is not None:
        parked_r = checked("--parked-out", parked_out)
        if _same_file(parked_r, out_r):
            ap.error("--parked-out must name a different file than --out")
        if is_queue(parked_r):
            ap.error("--parked-out must name a different file than --card-queue")
        try:
            links = (_link(parked_r, out_r), _link(out_r, parked_r))
        except ValueError:   # (r2 A7) _link across two volumes
            ap.error("--out and --parked-out need a relative link between them (same volume): %s, %s" % (args.out, parked_out))
        main_text, parked_text = render_split(data, *links)
        files = [(args.out, out_r, main_text), (parked_out, parked_r, parked_text)]
        if _budget_size(main_text) > ROADMAP_BUDGET_BYTES:
            # (r3 A1, A2) never written: the hosted parity test refuses it, and a smaller tier could drop an open owner row the single
            # file (the drift detector's render) lists. The pointer costs more than a short parked section, or the open table alone is over.
            _die("%s would be %d bytes, over its %d-byte budget (its open table and drain at render()'s tier plus the pointer to %s); "
                 "no output file was changed" % (args.out, _budget_size(main_text), ROADMAP_BUDGET_BYTES, parked_out))
        if _budget_size(parked_text) > PARKED_BUDGET_BYTES:
            print("render_roadmap: warning: %s is over its %d-byte budget at the narrowest note width %d; the note cut dropped "
                  "no line" % (parked_out, PARKED_BUDGET_BYTES, PARKED_NOTE_WIDTHS[-1]), file=sys.stderr)
    else:
        files = [(args.out, out_r, render(data))]
    if args.check:
        try:   # (r7 pass 11 A2 sibling) the reads never follow a folder rotated since the checks
            for folder, expected in _output_folders(files, folders).items():
                hold.add(folder, expected)
        except OSError as exc:
            print("render_roadmap: could not hold the folders of the outputs (%s); the pair is not confirmed current" % exc, file=sys.stderr)
            return 1
        problems = [p for p in (_stale(*f) for f in files) if p]
        if len(files) == 2 and not problems and _stale(*files[0]):   # (r3 A7) main read again after parked: both reads saw one pair
            problems.append("render_roadmap: %s changed during the check (another writer?); re-run --check" % files[0][0])
        for _shown, resolved, _text in files:
            try:
                hold.still(resolved)
            except OSError as exc:
                problems.append("render_roadmap: %s; the pair is not confirmed current" % exc)
        for p in problems:
            print(p, file=sys.stderr)
        return 1 if problems else 0
    _write_all(files, (queue_r, args.card_queue), read_id, folders, hold)   # (r8 pass 12 A2) the resolved file AND the name, re-checked
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
