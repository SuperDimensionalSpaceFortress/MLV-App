"""Tests for render_roadmap.py: docs/roadmap.md rendered from the board's card-queue.json.

The real card-queue.json is board-local (gitignored) and absent from hosted CI, so every
case here runs against `testdata/render_roadmap_card_queue.json` or rows built in memory.
Run: py -3 -m unittest tools.coordination.test_render_roadmap -v
"""

from __future__ import annotations

import contextlib
import contextvars
import copy
import importlib.util
import io
import json
import re
import subprocess
import sys
import tempfile
import threading
import unittest
import gc
import weakref
from unittest import mock
from datetime import date
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "render_roadmap.py"
FIXTURE = HERE / "testdata" / "render_roadmap_card_queue.json"

_spec = importlib.util.spec_from_file_location("render_roadmap", SCRIPT)
render_roadmap = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(render_roadmap)


def load_fixture() -> dict:
    return json.loads(FIXTURE.read_text(encoding="utf-8"))


def row(card: str, state: str, stamp: str, kind: str = "product", priority: int = 3, **extra) -> dict:
    base = {
        "card": card, "kind": kind, "priority": priority, "state": state,
        "source_ledger_stamp": stamp, "source_ledger_line": 1, "order_chain": None,
        "notes": "", "evidence": "",
    }
    base.update(extra)
    return base


def synthetic(open_n: int, landed_n: int, queued_n: int) -> dict:
    """Board with exactly open_n open rows, landed_n landings and queued_n intakes in the window.

    Open rows are stamped before the window so they add no intake; intakes are parked rows
    stamped inside it; landings are merged rows whose declared@ stamp is inside it.
    """
    old = "2026-09-01T00:00:00Z"
    rows = [row("OPEN-%d" % i, "queued", old) for i in range(open_n)]
    rows += [row("LANDED-%d" % i, "merged", old, evidence="declared@2026-10-22T09:00:00Z") for i in range(landed_n)]
    rows += [row("INTAKE-%d" % i, "parked", "2026-10-22T09:00:00Z") for i in range(queued_n)]
    return {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-10-23T12:00:00Z", "rows": rows}


def owner_reference(text: str) -> bool:
    """The file still points owner asks at card-queue.json: the collapsed owner line, or (lean layout, r2 pass 5 A1) the lean owner header.
    (r3, pass 7 A8) Scoped: the collapsed line counts only as a whole line of the "## Parked owner asks" section and the pointer only in the
    header above `generated_from:`, so a park note that quotes either is never read as the reference. (pass 8 A4) A CRLF checkout reads the same."""
    text = text.replace("\r\n", "\n")
    if "\ngenerated_from:" not in text:   # (r6, sol r5 hardening) without the delimiter "the header" is the whole file, park notes included
        raise AssertionError("the roadmap header delimiter `generated_from:` is missing from the rendered text")
    header = text.split("\ngenerated_from:", 1)[0]
    owner_section = text.split("\n## Parked owner asks\n", 1)[1].split("\n## ", 1)[0] if "\n## Parked owner asks\n" in text else ""
    # (r7, sol r6 hardening) a line ends at LF or CRLF and nowhere else: str.splitlines() also breaks at VT, FF, FS, NEL and U+2028, which would
    # read a pointer glued between two of them inside one line of text as a line of its own.
    return render_roadmap.OWNER_COLLAPSED_LINE in owner_section.split("\n") or "`card-queue.json` holds them" in header


def _heading_span(text: str, heading: str, required: bool = True) -> "tuple[int, int]":
    """(start, end) of the first line that IS `heading` (CRLF or LF). (r4, sol r3 hardening, pass 8 A5) A section heading is a whole line: a
    scope note or park note that quotes "## Parked with reason" mid-line is text, not the section. (r5, sol r4 hardening) A heading that is
    missing is an AssertionError, not an empty section: a test that inspects a required section (and asserts an owner is NOT in it) must
    fail when the section itself is gone. `required=False` is for a test that asserts the heading is absent: it gets (len, len)."""
    m = re.search(r"^%s(?=\r?\n|\Z)" % re.escape(heading), text, re.M)   # (r8, sol r7 A5) LF, CRLF or the end of the text: never a lone CR
    if m:
        return m.start(), m.end()
    if required:
        raise AssertionError("heading %r is missing from the rendered text" % heading)
    return len(text), len(text)


def before_heading(text: str, heading: str, required: bool = True) -> str:
    return text[: _heading_span(text, heading, required)[0]]


def after_heading(text: str, heading: str, required: bool = True) -> str:
    return text[_heading_span(text, heading, required)[1]:]


def between_headings(text: str, first: str, second: str, required: bool = True) -> str:
    return before_heading(after_heading(text, first, required), second, required)


def table_cards(text: str) -> list[str]:
    """Card column of the open-rows table, in rendered order."""
    out = []
    for line in before_heading(text, "## Drain").splitlines():
        cells = [c.strip() for c in line.strip().strip("|").split("|")]
        if line.startswith("| ") and len(cells) == 6 and cells[0].isdigit():
            out.append(cells[1])
    return out


class OpenTableTests(unittest.TestCase):
    def setUp(self) -> None:
        self.text = render_roadmap.render(load_fixture())

    def test_sorted_by_priority_then_stamp_then_card(self) -> None:
        # P1: C and D share a stamp (tie broken by card name), B is later; P2: A.
        self.assertEqual(
            table_cards(self.text), ["OPEN-C-P1-TIE", "OPEN-D-P1-TIE", "OPEN-B-P1-LATE", "OPEN-A-P2"]
        )

    def test_merged_parked_and_other_kinds_are_not_open_rows(self) -> None:
        cards = table_cards(self.text)
        for absent in ("PARKED-E", "PARKED-NOTELESS", "MERGED-F-DECLARED", "TOOLING-J-OPEN",
                       "PLAYBACK-NAMED-UNCLASSIFIED-K"):
            self.assertNotIn(absent, cards)

    def test_row_columns(self) -> None:
        self.assertIn("| P | card | kind | state | queued since | order_chain |", self.text)
        self.assertIn("| 1 | OPEN-C-P1-TIE | product | pr-open | 2026-10-18 | ORDER-20261022T080000Z #1 first |", self.text)
        self.assertIn(
            "| 1 | OPEN-B-P1-LATE | product | declared | 2026-10-22 | ORDER-20261022T080000Z #2 after OPEN-C-P1-TIE |",
            self.text,
        )
        self.assertIn("| 1 | OPEN-D-P1-TIE | playback | running | 2026-10-18 | - |", self.text)


class ParkedSectionTests(unittest.TestCase):
    def setUp(self) -> None:
        self.text = render_roadmap.render(load_fixture())
        self.section = after_heading(self.text, "## Parked with reason")

    def test_lists_only_parked_product_rows(self) -> None:
        self.assertIn("PARKED-E", self.section)
        self.assertIn("PARKED-NOTELESS", self.section)
        self.assertNotIn("OPEN-A-P2", self.section)
        self.assertNotIn("MERGED-F-DECLARED", self.section)

    def test_note_is_truncated_to_140_chars(self) -> None:
        line = next(l for l in self.section.splitlines() if "PARKED-E" in l)
        note = line.split("PARKED-E", 1)[1].lstrip(" :-()P0123456789")
        self.assertLessEqual(len(note), 140)
        self.assertTrue(note.startswith("waiting on the owner clip."), note)
        self.assertNotIn("readable", line)

    def test_a_short_note_is_kept_whole_and_an_empty_one_says_so(self) -> None:
        data = load_fixture()
        data["rows"].append(row("PARKED-SHORT", "parked", "2026-10-02T00:00:00Z", notes="line one\nline two"))
        section = after_heading(render_roadmap.render(data), "## Parked with reason")
        self.assertIn("line one line two", section)
        self.assertIn("(no note)", section)


SCOPE_NOTE = {
    "title": "macOS scope (owner ruling 2026-10-25T00:44:41Z)",
    "text": "Deferred: macOS feature, performance and GPU work (DEFERRED-ONE, DEFERRED-TWO) until the "
            "portable path is solid. Not deferred: macOS compilation stays green (KEPT-ONE, PR #9001).",
}
SCOPE_NOTE_LINE = "**%s.** %s" % (SCOPE_NOTE["title"], SCOPE_NOTE["text"])


class ScopeNoteTests(unittest.TestCase):
    """A scope note (for example the owner's macOS ruling) renders only from card-queue data, never from code."""

    def with_notes(self, *notes: dict) -> dict:
        data = load_fixture()
        data["scope_notes"] = list(notes)
        return data

    def test_a_queue_without_scope_notes_renders_no_note(self) -> None:
        text = render_roadmap.render(load_fixture())
        self.assertNotIn("scope", text.lower().replace("scoped", ""))
        self.assertNotIn("Not deferred", text)
        self.assertNotRegex(text, r"PR #\d+")

    def test_a_note_never_names_a_pr_number_or_card_that_is_not_in_the_queue_data(self) -> None:
        text = render_roadmap.render(self.with_notes({"title": "Other ruling", "text": "Plain text only."}))
        self.assertNotRegex(text, r"PR #\d+")
        for card in ("MAC-LINUX-BUILD-RESTORE-1", "MAC-MINI-BUILD-HOST-1", "GPU-METAL-BACKEND-1"):
            self.assertNotIn(card, text)

    def test_the_renderer_source_holds_no_pr_number_or_ruling_card_literal(self) -> None:
        source = SCRIPT.read_text(encoding="utf-8")
        self.assertNotRegex(source, r"PR #\d+")
        for literal in ("MAC-LINUX-BUILD-RESTORE-1", "CPU-NEON-HOT-KERNELS-1", "2026-10-25T00:44:41Z"):
            self.assertNotIn(literal, source)

    def test_note_sits_beside_the_open_table_and_the_parked_section(self) -> None:
        text = render_roadmap.render(self.with_notes(SCOPE_NOTE))
        self.assertEqual(text.count(SCOPE_NOTE_LINE), 2)
        open_part, rest = before_heading(text, "## Drain"), after_heading(text, "## Drain")
        self.assertIn(SCOPE_NOTE_LINE, open_part)
        self.assertLess(open_part.index(SCOPE_NOTE_LINE), open_part.index("| P | card |"))
        self.assertIn(SCOPE_NOTE_LINE, after_heading(rest, "## Parked with reason"))

    def test_note_text_is_data_so_the_not_deferred_clause_survives_verbatim(self) -> None:
        text = render_roadmap.render(self.with_notes(SCOPE_NOTE))
        self.assertIn("Not deferred: macOS compilation stays green (KEPT-ONE, PR #9001).", text)

    def test_several_notes_render_in_queue_order(self) -> None:
        second = {"title": "Second", "text": "Later note."}
        text = render_roadmap.render(self.with_notes(SCOPE_NOTE, second))
        part = before_heading(text, "## Drain")
        self.assertLess(part.index(SCOPE_NOTE_LINE), part.index("**Second.** Later note."))

    def test_empty_scope_notes_list_renders_no_note(self) -> None:
        self.assertEqual(render_roadmap.render(self.with_notes()), render_roadmap.render(load_fixture()))

    def test_a_note_is_rendered_by_the_cli_from_the_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            queue, out = Path(tmp) / "card-queue.json", Path(tmp) / "roadmap.md"
            queue.write_text(json.dumps(self.with_notes(SCOPE_NOTE)), encoding="utf-8")
            done = subprocess.run([sys.executable, str(SCRIPT), "--card-queue", str(queue), "--out", str(out)],
                                  capture_output=True, text=True)
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertEqual(out.read_text(encoding="utf-8").count(SCOPE_NOTE_LINE), 2)


class DrainTests(unittest.TestCase):
    def test_open_count_and_per_day_table_on_the_fixture(self) -> None:
        text = render_roadmap.render(load_fixture())
        self.assertIn("product+playback open: 4", text)
        self.assertIn("| day (UTC) | landed | queued |", text)
        # Landed: F by declared@ (10-21), H by pinned_utc (10-22), G by its own stamp (10-23).
        for line in ("| 2026-10-17 | 0 | 0 |", "| 2026-10-18 | 0 | 2 |", "| 2026-10-19 | 0 | 1 |",
                     "| 2026-10-20 | 0 | 1 |", "| 2026-10-21 | 1 | 0 |", "| 2026-10-22 | 1 | 1 |",
                     "| 2026-10-23 | 1 | 1 |", "| total | 3 | 6 |"):
            self.assertIn(line, text)

    def test_rows_outside_the_window_are_not_counted(self) -> None:
        # MERGED-I-OLD (10-02) and PARKED-NOTELESS (10-01) are both before 2026-10-17.
        self.assertIn("| total | 3 | 6 |", render_roadmap.render(load_fixture()))

    def test_does_not_drain_when_queued_reaches_landed(self) -> None:
        text = render_roadmap.render(load_fixture())
        self.assertIn("does not drain (queued >= landed)", text)
        self.assertNotIn("drains in", text)

    def test_equal_intake_and_landings_does_not_drain(self) -> None:
        self.assertIn("does not drain (queued >= landed)", render_roadmap.render(synthetic(4, 7, 7)))

    def test_drains_in_whole_days(self) -> None:
        # net +7 over 7 days = 1/day, 4 open -> 4 days.
        text = render_roadmap.render(synthetic(4, 14, 7))
        self.assertIn("at the 7-day mean, product drains in 4 days", text)

    def test_drain_days_round_up(self) -> None:
        # net +3 over 7 days; 5 open -> 35/3 = 11.67 -> 12 days.
        self.assertIn("at the 7-day mean, product drains in 12 days", render_roadmap.render(synthetic(5, 10, 7)))

    def test_nothing_open_is_drained_not_never(self) -> None:
        text = render_roadmap.render(synthetic(0, 1, 3))
        self.assertIn("product is drained (0 open)", text)
        self.assertNotIn("does not drain", text)

    def test_merged_row_with_no_timestamp_but_its_stamp_lands_on_that_day(self) -> None:
        data = synthetic(1, 0, 0)
        data["rows"].append(row("LANDED-BY-STAMP", "merged", "2026-10-20T05:00:00Z"))
        self.assertIn("| 2026-10-20 | 1 | 1 |", render_roadmap.render(data))


class OutputShapeTests(unittest.TestCase):
    def test_deterministic_and_dated_only_by_the_card_queue(self) -> None:
        a = render_roadmap.render(load_fixture())
        b = render_roadmap.render(load_fixture())
        self.assertEqual(a, b)
        self.assertIn("generated_from: 2026-10-23T12:00:00Z", a)
        # A different generated_utc is the only thing that may move the dated lines.
        other = load_fixture()
        other["generated_utc"] = "2026-10-24T12:00:00Z"
        self.assertNotEqual(a, render_roadmap.render(other))

    def test_row_order_in_the_input_does_not_matter(self) -> None:
        data = load_fixture()
        shuffled = copy.deepcopy(data)
        shuffled["rows"].reverse()
        self.assertEqual(render_roadmap.render(data), render_roadmap.render(shuffled))

    def test_header_names_card_queue_as_the_source_and_disclaims_it_as_gitignored(self) -> None:
        text = render_roadmap.render(load_fixture())
        self.assertIn("card-queue.json", text)
        self.assertIn("gitignored", text)
        self.assertNotIn("dual-lane/queue.json", text)

    def test_header_states_the_true_refresh_cadence_not_a_check_caller(self) -> None:
        # No caller runs `--check`; the hub renders an untracked live copy hourly and a drift
        # detector may file a refresh card. The tracked header must say that, not claim a check.
        text = render_roadmap.render(load_fixture())
        self.assertNotIn("The hub checks freshness with `--check`", text)
        self.assertIn("heartbeat/roadmap-live.md", text)
        self.assertIn("every hour", text)
        self.assertIn("7 or more days old", text)
        self.assertIn("refresh card", text)
        self.assertIn("`--check` is manual; no CI runs it", text)
        # the drift detector compares card names, priorities and the WORDS of the scope notes above the open table (whitespace-normalised): not the
        # generated stamp, the Drain section, a state-only change or the parked notes (r3 sol blocker D-06: "notes differ" claimed all of them)
        # (the header must not use the word "scope": a queue without scope notes renders none, see ScopeNoteTests)
        self.assertIn("open cards, priorities or pre-table note words differ", text)
        self.assertNotIn("or notes differ", text)
        # r4 (sol + opus blocker): the filing promise is conditional. The detector reads every table row's priority as an integer and throws on
        # anything else, so a render holding a row it cannot read (the capped owner summary row's "-" priority, an empty state, a boolean or
        # out-of-Int64 priority) is verdict=unknown and files nothing. The header must say so; "this file is" names the tracked file, not the live copy.
        self.assertIn("a drift detector may file a refresh card, or none if a row will not parse.", text)
        # r5 (sol adversary A1, major): "files" promised a card, but the detector has more gates than the parse (it never files twice in 7 days,
        # nor when a card for the day exists, nor while its state or the ledger is unreadable). The header says "may", never an unconditional "files".
        self.assertNotIn("detector files", text)
        self.assertIn("If they differ, `card-queue.json`\nwins", text)
        self.assertIn("When this file is\n7 or more days old and its open cards", text)

    def test_the_header_condition_matches_a_render_the_detector_cannot_read(self) -> None:
        # The case the header's "or none" names, built from the real renderer: more owner asks of another kind than OWNER_LIST_MAX makes the
        # renderer append a summary row whose priority cell is "-", which the detector refuses (roadmap-tracked-drift.ps1 priority-not-integer).
        data = load_fixture()
        data["rows"] = [dict(card="OWN-%02d" % i, kind="hub-tooling", priority=3, state="queued",
                             source_ledger_stamp="2026-10-20T00:00:00Z", origin="owner") for i in range(render_roadmap.OWNER_LIST_MAX + 1)]
        text = render_roadmap.render(data)
        self.assertIn("| - | ... and 1 more open owner asks of another kind (card-queue.json) | - | - | - | - |", text)
        self.assertIn("or none if a row will not parse", text)

    def test_the_bare_tier_header_drops_the_false_claim_at_master_s_byte_count(self) -> None:
        # The bare tier is held to master's byte count (the 20000-byte window): its true sentence is the same 40 bytes as the false one it replaces.
        false_claim = "The hub checks freshness with `--check`."
        true_claim = "`--check` is manual; no hub job runs it."
        self.assertEqual(len(true_claim.encode("utf-8")), len(false_claim.encode("utf-8")))
        base = render_roadmap._render_base(load_fixture())
        self.assertNotIn("checks freshness", base)
        self.assertIn("re-render, do not edit by hand. " + true_claim + "\n", base)

    def test_ends_with_one_newline_and_has_no_carriage_returns(self) -> None:
        text = render_roadmap.render(load_fixture())
        self.assertTrue(text.endswith("\n") and not text.endswith("\n\n"))
        self.assertNotIn("\r", text)


class CliTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.out = Path(self.tmp.name) / "roadmap.md"

    def run_cli(self, *args: str) -> subprocess.CompletedProcess:
        return subprocess.run([sys.executable, str(SCRIPT), *args], capture_output=True, text=True, timeout=60)

    def test_writes_the_rendered_file(self) -> None:
        proc = self.run_cli("--card-queue", str(FIXTURE), "--out", str(self.out))
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.out.read_bytes().decode("utf-8"), render_roadmap.render(load_fixture()))

    def test_check_passes_on_a_fresh_file_and_fails_on_a_drifted_one(self) -> None:
        self.run_cli("--card-queue", str(FIXTURE), "--out", str(self.out))
        ok = self.run_cli("--card-queue", str(FIXTURE), "--out", str(self.out), "--check")
        self.assertEqual(ok.returncode, 0, ok.stderr)
        before = self.out.read_bytes()
        self.out.write_text(self.out.read_text(encoding="utf-8") + "extra line\n", encoding="utf-8")
        bad = self.run_cli("--card-queue", str(FIXTURE), "--out", str(self.out), "--check")
        self.assertEqual(bad.returncode, 1)
        self.assertNotEqual(self.out.read_bytes(), before, "--check must not rewrite the file")

    def test_check_does_not_write(self) -> None:
        self.run_cli("--card-queue", str(FIXTURE), "--out", str(self.out), "--check")
        self.assertFalse(self.out.exists())

    def test_check_fails_when_the_file_is_missing(self) -> None:
        self.assertEqual(self.run_cli("--card-queue", str(FIXTURE), "--out", str(self.out), "--check").returncode, 1)

    def test_check_tolerates_a_crlf_checkout(self) -> None:
        self.run_cli("--card-queue", str(FIXTURE), "--out", str(self.out))
        self.out.write_bytes(self.out.read_bytes().replace(b"\n", b"\r\n"))
        self.assertEqual(self.run_cli("--card-queue", str(FIXTURE), "--out", str(self.out), "--check").returncode, 0)

    def test_drain_line_prints_one_line_and_needs_no_out(self) -> None:
        proc = self.run_cli("--card-queue", str(FIXTURE), "--drain-line")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(
            proc.stdout,
            "Product drain: 4 open, 3 landed vs 6 queued over 7 UTC days "
            "(card-queue 2026-10-23T12:00:00Z): does not drain (queued >= landed)\n",
        )

    def test_drain_line_writes_nothing_even_with_out(self) -> None:
        self.run_cli("--card-queue", str(FIXTURE), "--out", str(self.out), "--drain-line")
        self.assertFalse(self.out.exists())

    def test_drain_line_function_carries_the_days(self) -> None:
        self.assertIn("drains in 4 days", render_roadmap.drain_line(synthetic(4, 14, 7)))

    def test_out_is_required_unless_drain_line(self) -> None:
        self.assertEqual(self.run_cli("--card-queue", str(FIXTURE)).returncode, 2)

    def test_card_queue_is_required(self) -> None:
        self.assertEqual(self.run_cli("--out", str(self.out)).returncode, 2)

    def test_missing_or_foreign_card_queue_exits_2_without_touching_out(self) -> None:
        missing = self.run_cli("--card-queue", str(Path(self.tmp.name) / "nope.json"), "--out", str(self.out))
        self.assertEqual(missing.returncode, 2)
        foreign = Path(self.tmp.name) / "foreign.json"
        foreign.write_text(json.dumps({"schema": "something/else", "rows": []}), encoding="utf-8")
        self.assertEqual(self.run_cli("--card-queue", str(foreign), "--out", str(self.out)).returncode, 2)
        self.assertFalse(self.out.exists())


class InputValidationTests(unittest.TestCase):
    """Malformed card-queue values exit 2 naming file, row and field; they never traceback (exit 1)."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.queue = Path(self.tmp.name) / "card-queue.json"
        self.out = Path(self.tmp.name) / "roadmap.md"

    def run_main(self, data: dict) -> tuple[int, str]:
        """main([...]) against a temp card-queue.json; returns (SystemExit code or return value, stderr)."""
        self.queue.write_text(json.dumps(data), encoding="utf-8")
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            try:
                code = render_roadmap.main(["--card-queue", str(self.queue), "--out", str(self.out)])
            except SystemExit as exc:
                code = exc.code
        return code, err.getvalue()

    def assert_rejected(self, data: dict, *needles: str) -> None:
        code, err = self.run_main(data)
        self.assertEqual(code, 2, err)
        for needle in (str(self.queue), *needles):
            self.assertIn(needle, err)
        self.assertFalse(self.out.exists())

    def test_scope_notes_that_is_not_a_list_exits_2(self) -> None:
        data = synthetic(1, 0, 0)
        data["scope_notes"] = "a string"
        self.assert_rejected(data, "scope_notes")

    def test_scope_note_without_string_title_and_text_exits_2_naming_the_entry(self) -> None:
        for bad in ({"text": "no title"}, {"title": "no text"}, {"title": 1, "text": "x"},
                    {"title": "t", "text": 2}, {"title": "", "text": "x"}, "bare string"):
            with self.subTest(note=bad):
                data = synthetic(1, 0, 0)
                data["scope_notes"] = [bad]
                self.assert_rejected(data, "scope_notes", "entry 0")

    def test_malformed_generated_utc_exits_2(self) -> None:
        data = synthetic(1, 0, 0)
        data["generated_utc"] = "not-a-date"
        self.assert_rejected(data, "generated_utc")

    def test_malformed_source_ledger_stamp_exits_2_naming_the_row(self) -> None:
        data = synthetic(2, 0, 0)
        data["rows"][1]["source_ledger_stamp"] = "2026-13-45T00:00:00Z"
        self.assert_rejected(data, "row 1", "source_ledger_stamp")

    def test_non_string_pinned_utc_exits_2_naming_the_row(self) -> None:
        data = synthetic(1, 1, 0)
        data["rows"][1]["pinned_utc"] = 20261023
        self.assert_rejected(data, "row 1", "pinned_utc")

    def test_order_chain_as_a_string_exits_2_naming_the_row(self) -> None:
        data = synthetic(2, 0, 0)
        data["rows"][1]["order_chain"] = "ORDER-1 #1 first"
        self.assert_rejected(data, "row 1", "order_chain")

    def test_order_chain_missing_index_exits_2_naming_the_row(self) -> None:
        data = synthetic(2, 0, 0)
        data["rows"][1]["order_chain"] = {"chain": "ORDER-1", "predecessor": None}
        self.assert_rejected(data, "row 1", "order_chain", "index")

    def test_other_order_chain_shapes_exit_2(self) -> None:
        for bad in ({"chain": 7, "index": 1}, {"chain": "C", "index": "1"}, {"chain": "C", "index": True},
                    {"chain": "C", "index": 1, "predecessor": 5}):
            with self.subTest(order_chain=bad):
                data = synthetic(1, 0, 0)
                data["rows"][0]["order_chain"] = bad
                self.assert_rejected(data, "row 0", "order_chain")

    def test_malformed_merged_utc_exits_2_even_on_an_unmerged_row(self) -> None:
        data = synthetic(1, 0, 0)
        data["rows"][0]["merged_utc"] = "yesterday"
        self.assert_rejected(data, "row 0", "merged_utc")

    def test_a_well_formed_queue_still_renders(self) -> None:
        data = synthetic(2, 1, 1)
        data["rows"][0]["order_chain"] = {"chain": "ORDER-1", "index": 2, "predecessor": "OPEN-1"}
        data["rows"][1]["pinned_utc"] = "2026-10-22T01:00:00Z"
        code, err = self.run_main(data)
        self.assertEqual(code, 0, err)
        self.assertIn("ORDER-1 #2 after OPEN-1", self.out.read_text(encoding="utf-8"))

    def test_merged_utc_beats_the_newest_other_stamp(self) -> None:
        # Declared 10-21 would win max(); the row's own merged_utc says it landed 10-19.
        data = synthetic(1, 0, 0)
        data["rows"].append(row("MERGED-OWN-STAMP", "merged", "2026-10-18T05:00:00Z",
                                evidence="declared@2026-10-21T05:00:00Z", pinned_utc="2026-10-22T05:00:00Z",
                                merged_utc="2026-10-19T08:00:00Z"))
        text = render_roadmap.render(data)
        self.assertIn("| 2026-10-19 | 1 | 0 |", text)
        self.assertIn("| 2026-10-21 | 0 | 0 |", text)
        self.assertIn("| 2026-10-22 | 0 | 0 |", text)

    def test_without_merged_utc_the_newest_stamp_is_still_the_approximation(self) -> None:
        data = synthetic(1, 0, 0)
        data["rows"].append(row("MERGED-NO-OWN-STAMP", "merged", "2026-10-18T05:00:00Z",
                                evidence="declared@2026-10-21T05:00:00Z", pinned_utc="2026-10-22T05:00:00Z"))
        self.assertIn("| 2026-10-22 | 1 | 0 |", render_roadmap.render(data))


class DeclaredTokenTests(unittest.TestCase):
    """A `declared@` token in `evidence` is validated as a whole token; none is silently skipped."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.queue = Path(self.tmp.name) / "card-queue.json"
        self.out = Path(self.tmp.name) / "roadmap.md"

    def run_main(self, data: dict) -> tuple[int, str]:
        self.queue.write_text(json.dumps(data), encoding="utf-8")
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            try:
                code = render_roadmap.main(["--card-queue", str(self.queue), "--out", str(self.out)])
            except SystemExit as exc:
                code = exc.code
        return code, err.getvalue()

    def merged(self, evidence: str) -> dict:
        data = synthetic(1, 0, 0)
        data["rows"].append(row("MERGED-DECLARED", "merged", "2026-10-18T05:00:00Z", evidence=evidence))
        return data

    def test_malformed_declared_token_exits_2_naming_the_row_and_the_field(self) -> None:
        for bad in ("declared@garbage", "declared@2026-10-3T1:2:3Z", "declared@2026-10-21",
                    "declared@2026-10-21T05:00:00", "declared@2026-10-21T05:00:00Zjunk", "declared@"):
            with self.subTest(token=bad):
                code, err = self.run_main(self.merged("hub touched it; " + bad))
                self.assertEqual(code, 2, err)
                for needle in (str(self.queue), "row 1", "MERGED-DECLARED", "evidence", bad):
                    self.assertIn(needle, err)
                self.assertFalse(self.out.exists())

    def test_one_malformed_token_among_good_ones_still_exits_2(self) -> None:
        code, err = self.run_main(self.merged("declared@2026-10-20T05:00:00Z declared@bad declared@2026-10-21T05:00:00Z"))
        self.assertEqual(code, 2, err)
        self.assertIn("declared@bad", err)

    def test_well_formed_tokens_with_trailing_punctuation_still_render(self) -> None:
        code, err = self.run_main(self.merged("(declared@2026-10-20T05:00:00Z), then declared@2026-10-21T05:00:00Z."))
        self.assertEqual(code, 0, err)
        self.assertIn("| 2026-10-21 | 1 | 0 |", self.out.read_text(encoding="utf-8"))

    def test_non_zero_padded_stamp_would_win_the_string_max_so_it_is_rejected(self) -> None:
        # As strings "2026-10-9..." > "2026-10-21...", so max() would land the row on the wrong day.
        self.assertGreater("2026-10-9T05:00:00Z", "2026-10-21T05:00:00Z")
        code, err = self.run_main(self.merged("declared@2026-10-21T05:00:00Z declared@2026-10-9T05:00:00Z"))
        self.assertEqual(code, 2, err)
        self.assertIn("evidence", err)

    def test_zero_padded_stamps_land_on_the_newest_day_whatever_the_token_order(self) -> None:
        for evidence in ("declared@2026-10-09T05:00:00Z declared@2026-10-21T05:00:00Z",
                         "declared@2026-10-21T05:00:00Z declared@2026-10-09T05:00:00Z"):
            with self.subTest(evidence=evidence):
                self.assertIn("| 2026-10-21 | 1 | 0 |", render_roadmap.render(self.merged(evidence)))

    def test_same_priority_and_stamp_order_by_card_name_as_strings(self) -> None:
        data = synthetic(0, 0, 0)
        data["rows"] += [row("CARD-9", "queued", "2026-10-20T00:00:00Z"), row("CARD-10", "queued", "2026-10-20T00:00:00Z")]
        self.assertEqual(table_cards(render_roadmap.render(data)), ["CARD-10", "CARD-9"])

    def test_legend_says_merged_utc_is_preferred_and_the_fallback_is_approximate(self) -> None:
        legend = next(l for l in render_roadmap.render(load_fixture()).splitlines() if l.startswith("Landed = "))
        self.assertIn("merged_utc", legend)
        self.assertIn("approximate", legend)
        self.assertIn("queued = rows of any state by `source_ledger_stamp`", legend)


class OwnerAskTests(unittest.TestCase):
    """OWNER-ASK-PARK-GUARD-1 (d): origin=owner rows count whatever their kind, and parked owner asks get their own section."""

    def owner_board(self) -> dict:
        data = load_fixture()
        data["rows"] += [
            row("OWNER-TOOL-OPEN", "queued", "2026-10-22T10:00:00Z", kind="hub-tooling", priority=2, origin="owner"),
            row("OWNER-UNC-PARKED", "parked", "2026-10-13T08:00:00Z", kind="unclassified", priority=3, origin="owner",
                notes="INTAKE-GUARD 2026-10-13: queued>landed 3 days; park, not drop"),
            row("OWNER-PROD-PARKED", "parked", "2026-10-01T08:00:00Z", kind="product", priority=6, origin="owner",
                notes="throughput swarm 3", pinned_utc="2026-10-20T08:00:00Z"),
            row("HUB-TOOL-PARKED", "parked", "2026-10-22T10:00:00Z", kind="hub-tooling", priority=3, origin="hub",
                notes="not an owner ask"),
        ]
        return data

    def test_an_open_owner_ask_of_any_kind_is_on_the_open_table_and_counted(self) -> None:
        text = render_roadmap.render(self.owner_board())
        self.assertIn("OWNER-TOOL-OPEN", table_cards(text))
        self.assertIn("| 2 | OWNER-TOOL-OPEN | hub-tooling (owner) | queued | 2026-10-22 | - |", text)
        self.assertIn("product+playback open: 5 (incl. 1 owner ask of another kind)", text)

    def test_a_non_owner_tooling_row_is_still_not_counted(self) -> None:
        text = render_roadmap.render(self.owner_board())
        self.assertNotIn("TOOLING-J-OPEN", table_cards(text))
        self.assertNotIn("HUB-TOOL-PARKED", text)

    def test_owner_intake_counts_in_the_queued_column(self) -> None:
        # fixture 10-22 has OPEN-B (1 queued); OWNER-TOOL-OPEN adds one more on 10-22, OWNER-UNC-PARKED is outside the window
        self.assertIn("| 2026-10-22 | 1 | 2 |", render_roadmap.render(self.owner_board()))

    def test_parked_owner_asks_section_lists_reason_and_age(self) -> None:
        text = render_roadmap.render(self.owner_board())
        self.assertIn("## Parked owner asks", text.splitlines())
        section = between_headings(text, "## Parked owner asks", "## Parked with reason")
        self.assertIn("- OWNER-UNC-PARKED (P3, unclassified): parked 10 d (since 2026-10-13): INTAKE-GUARD 2026-10-13", section)
        # the park age counts from pinned_utc when the row has one (the hub's -Set park), else from source_ledger_stamp
        self.assertIn("- OWNER-PROD-PARKED (P6, product): parked 3 d (since 2026-10-20): throughput swarm 3", section)
        self.assertLess(section.index("OWNER-UNC-PARKED"), section.index("OWNER-PROD-PARKED"), "the longest-parked ask comes first")

    def test_owner_ask_reason_is_cut_at_100_chars(self) -> None:
        data = self.owner_board()
        data["rows"].append(row("OWNER-LONG-PARKED", "parked", "2026-10-15T08:00:00Z", kind="hygiene", origin="owner", notes="x" * 300))
        line = next(l for l in render_roadmap.render(data).splitlines() if l.startswith("- OWNER-LONG-PARKED"))
        self.assertTrue(line.endswith("x" * 97 + "..."), line)
        self.assertNotIn("x" * 98, line)

    def test_an_owner_ask_is_not_listed_twice(self) -> None:
        reason = after_heading(render_roadmap.render(self.owner_board()), "## Parked with reason")
        self.assertNotIn("OWNER-UNC-PARKED", reason)
        self.assertNotIn("OWNER-PROD-PARKED", reason)
        self.assertIn("PARKED-E", reason)

    def test_a_terminal_owner_park_is_not_an_undelivered_ask(self) -> None:
        # r2 A1: only the structured `resolution` field (written by Update-CardQueue.ps1 -Set -State parked -Resolution) closes an ask.
        data = self.owner_board()
        data["rows"] += [
            row("OWNER-DONE-PARKED", "parked", "2026-10-14T08:00:00Z", kind="factory", priority=2, origin="owner",
                notes="closed DONE by HUB-TICK 20261027T0931Z, no PR by design", resolution="done"),
            row("OWNER-SUPERSEDED-PARKED", "parked", "2026-10-14T08:00:00Z", kind="unclassified", priority=3, origin="owner",
                notes="superseded by OWNER-OTHER-3 r2", resolution="superseded"),
            row("OWNER-PRODUCT-NOGO", "parked", "2026-10-14T08:00:00Z", kind="product", priority=2, origin="owner",
                notes="design r1 says no", resolution="no_go"),
        ]
        text = render_roadmap.render(data)
        asks = between_headings(text, "## Parked owner asks", "## Parked with reason")
        reason = after_heading(text, "## Parked with reason")
        for card in ("OWNER-DONE-PARKED", "OWNER-SUPERSEDED-PARKED", "OWNER-PRODUCT-NOGO"):
            self.assertNotIn(card, asks)
        # a resolved owner ask of another kind is tooling churn like any other: counted on one line, not listed one by one
        self.assertNotIn("OWNER-DONE-PARKED", reason)
        self.assertIn("- 2 owner asks of another kind are closed with a resolution (done 1, superseded 1; card-queue.json)", reason)
        self.assertIn("- OWNER-PRODUCT-NOGO (P2, owner ask, no_go): design r1 says no", reason)
        self.assertIn("OWNER-UNC-PARKED", asks)

    # adversary pass 1 (review-adversary-OWNER-ASK-PARK-GUARD-1-r1-83d7e0ff) A1/A2/A3: each finding's input, verbatim.
    def one_owner(self, notes: str, stamp: str = "2026-10-22T23:59:00Z", **extra) -> dict:
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-10-23T00:00:00Z",
                "rows": [row("OWNER-1", "parked", stamp, kind="product", origin="owner", notes=notes, **extra)]}

    def owed(self, data: dict) -> str:
        return between_headings(render_roadmap.render(data), "## Parked owner asks", "## Parked with reason")

    def test_a1_an_unfinished_ask_naming_done_or_a_closed_card_stays_owed(self) -> None:
        for notes in ("waits for #123 to be done", "not DONE yet; waits for #123", "until it has shipped",
                      "stacked after CLOSED-CAPTIONS-1", "waits for NO-GO-GATE-1 and DUPLICATE-FRAMES-2 to land",
                      "never superseded by anything", "not closed by the hub"):
            with self.subTest(notes=notes):
                self.assertIn("OWNER-1", self.owed(self.one_owner(notes)))

    def test_r2_a1_a_terminal_park_word_without_a_resolution_stays_owed(self) -> None:
        # deny by default (fleet card mlv-app/spelling-chase-scanner-needs-a-deny-by-default-name): no note wording closes an owner ask
        for notes in ("closed DONE by HUB-TICK 20261027T0931Z", "r3 DONE verdict SPEEDUP", "design r1 NO_GO",
                      "parked DUPLICATE of OTHER-1", "superseded by OTHER-3 r2 DONE", "shipped as OTHER-2 r2",
                      "closed by HUB RULING 2026-11-05T01:19:19Z", "question answered, no successor", "not new work: legacy row"):
            with self.subTest(notes=notes):
                self.assertIn("OWNER-1", self.owed(self.one_owner(notes)))
                for resolution in render_roadmap.RESOLUTIONS:
                    self.assertNotIn("OWNER-1", self.owed(self.one_owner(notes, resolution=resolution)))

    def test_a2_age_is_elapsed_whole_days_not_a_date_difference(self) -> None:
        data = self.one_owner("waiting on #123", pinned_utc="2026-10-22T23:59:00Z")
        self.assertIn("- OWNER-1 (P3, product): parked 0 d (since 2026-10-22)", self.owed(data))
        data = self.one_owner("waiting on #123", stamp="2026-10-20T00:00:01Z")
        self.assertIn("parked 2 d (since 2026-10-20)", self.owed(data))

    def test_a3_longest_parked_first_compares_instants_not_strings(self) -> None:
        data = self.one_owner("waiting on #123")
        data["rows"] = [
            row("NEWER", "parked", "2026-10-22T23:59:00Z", kind="product", origin="owner", notes="waiting on #123",
                pinned_utc="2026-10-22T08:00:00.100Z"),
            row("OLDER", "parked", "2026-10-22T23:59:00Z", kind="product", origin="owner", notes="waiting on #123",
                pinned_utc="2026-10-22T08:00:00Z"),
        ]
        owed = self.owed(data)
        self.assertLess(owed.index("OLDER"), owed.index("NEWER"))

    def test_a3_sibling_open_rows_and_landing_compare_instants(self) -> None:
        data = synthetic(0, 0, 0)
        data["rows"] += [row("B-NEWER", "queued", "2026-10-20T08:00:00.100Z"), row("A-OLDER", "queued", "2026-10-20T08:00:00Z")]
        self.assertEqual(table_cards(render_roadmap.render(data)), ["A-OLDER", "B-NEWER"])
        landed = row("L", "merged", "2026-10-21T23:59:59.900Z", pinned_utc="2026-10-21T23:59:59Z")
        self.assertEqual(render_roadmap._landed_stamp(landed), "2026-10-21T23:59:59.900Z")

    # adversary pass 2 (review-adversary-OWNER-ASK-PARK-GUARD-1-r1-8d0a0bfd) A1-A4, A6, A7: each finding's input, verbatim.
    def test_p2_a1_a_condition_anywhere_earlier_in_the_clause_keeps_the_ask_owed(self) -> None:
        for notes in ("waits until #123 has shipped", "until BLOCKER-1 has shipped", "until the release branch has shipped"):
            with self.subTest(notes=notes):
                self.assertIn("OWNER-1", self.owed(self.one_owner(notes, stamp="2026-10-20T00:00:00Z")))

    def test_p2_a2_any_whitespace_inside_a_terminal_phrase_is_still_only_text(self) -> None:
        # r2 A1: the phrase no longer decides anything, however it is spaced; the resolution field does
        for notes in ("superseded  by OWNER-2", "superseded\nby OWNER-2"):
            with self.subTest(notes=notes):
                self.assertIn("OWNER-1", self.owed(self.one_owner(notes, stamp="2026-10-20T00:00:00Z")))
                self.assertNotIn("OWNER-1", self.owed(self.one_owner(notes, stamp="2026-10-20T00:00:00Z", resolution="superseded")))

    def test_p2_a3_a7_an_offset_stamp_counts_on_its_utc_day(self) -> None:
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-10-23T00:00:00Z",
                "rows": [row("OWNER-1", "merged", "2026-10-22T23:30:00-02:00", origin="owner", notes="waiting for #123",
                             pinned_utc="2026-10-23T00:30:00Z")]}
        text = render_roadmap.render(data)
        self.assertIn("| 2026-10-23 | 1 | 1 |", text)
        self.assertIn("| 2026-10-22 | 0 | 0 |", text)

    def test_p2_a4_seven_digit_fractions_are_not_truncated(self) -> None:
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-10-23T00:00:00.0000001Z",
                "rows": [row("OWNER-1", "parked", "2026-10-20T00:00:00Z", origin="owner", notes="waits for #123",
                             pinned_utc="2026-10-22T00:00:00.0000009Z")]}
        self.assertIn("parked 0 d (since 2026-10-22)", self.owed(data))
        data = synthetic(0, 0, 0)
        data["rows"] += [row("A-NEWER", "queued", "2026-10-22T08:00:00.0000009Z"), row("Z-OLDER", "queued", "2026-10-22T08:00:00.0000001Z")]
        self.assertEqual(table_cards(render_roadmap.render(data)), ["Z-OLDER", "A-NEWER"])
        landed = row("L", "merged", "2026-10-22T08:00:00.0000001Z", pinned_utc="2026-10-22T08:00:00.0000009Z")
        self.assertEqual(render_roadmap._landed_stamp(landed), "2026-10-22T08:00:00.0000009Z")

    def test_p2_a6_a_far_future_age_is_exact(self) -> None:
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "9999-12-31T00:00:00Z",
                "rows": [row("OWNER-1", "parked", "2026-10-20T00:00:00Z", origin="owner", notes="waits for #123",
                             pinned_utc="7262-02-02T00:00:00.000001Z")]}
        days = (date(9999, 12, 31) - date(7262, 2, 2)).days - 1   # one microsecond short of a whole day
        self.assertIn("parked %d d (since 7262-02-02)" % days, self.owed(data))

    def test_no_parked_owner_ask_says_so(self) -> None:
        text = render_roadmap.render(load_fixture())
        self.assertIn("## Parked owner asks", text.splitlines())
        self.assertIn("- (no owner ask is parked)", after_heading(text, "## Parked owner asks"))
        self.assertIn("product+playback open: 4\n", text)

    def test_non_string_origin_exits_2_naming_the_row(self) -> None:
        data = load_fixture()
        data["rows"][0]["origin"] = 1
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "q.json"
            p.write_text(json.dumps(data), encoding="utf-8")
            with contextlib.redirect_stderr(io.StringIO()) as err, self.assertRaises(SystemExit) as cm:
                render_roadmap._load(p)
        self.assertEqual(cm.exception.code, 2)
        self.assertIn("origin", err.getvalue())
        self.assertIn("OPEN-A-P2", err.getvalue())


_parity_spec = importlib.util.spec_from_file_location(
    "test_roadmap_queue_parity", HERE.parent / "repo_hygiene" / "test_roadmap_queue_parity.py")
_parity = importlib.util.module_from_spec(_parity_spec)
_parity_spec.loader.exec_module(_parity)
ROADMAP_BUDGET_BYTES = _parity.ROADMAP_BUDGET_BYTES   # the budget docs/roadmap.md is held to (test_roadmap_queue_parity.py)


class R2AdversaryTests(unittest.TestCase):
    """OWNER-ASK-PARK-GUARD-1 r2: the three open majors of review-adversary-OWNER-ASK-PARK-GUARD-1-r1-8ba4f8ab, each on its input."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def board(self, *rows: dict, generated: str = "2026-10-23T00:00:00Z") -> dict:
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": generated, "rows": list(rows)}

    def owner(self, card: str = "OWNER-1", notes: str = "waits for #123", **extra) -> dict:
        extra.setdefault("kind", "product")
        return row(card, "parked", extra.pop("stamp", "2026-10-20T00:00:00Z"), origin="owner", notes=notes, **extra)

    def owed(self, data: dict) -> str:
        return between_headings(render_roadmap.render(data), "## Parked owner asks", "## Parked with reason")

    def load_code(self, data: dict) -> tuple[int, str]:
        p = Path(self.tmp.name) / "q.json"
        p.write_text(json.dumps(data), encoding="utf-8")
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            try:
                render_roadmap._load(p)
                return 0, err.getvalue()
            except SystemExit as exc:
                return exc.code, err.getvalue()

    # A1 (introduced, major): conditional or negated completion text is not a verdict; deny by default.
    def test_a1_the_adversary_notes_stay_owed(self) -> None:
        for notes in ("after #123 has shipped", "hasn't shipped", "blocker #123 shipped; still waiting for #456", "not\nDONE"):
            with self.subTest(notes=notes):
                self.assertIn("OWNER-1", self.owed(self.board(self.owner(notes=notes))))

    def test_a1_only_a_closed_resolution_vocabulary_is_accepted(self) -> None:
        self.assertEqual(render_roadmap.RESOLUTIONS, ("done", "duplicate", "superseded", "no_go", "refused"))
        for bad in ("DONE", "shipped", "no-go", "", " done", 1, True, ["done"]):
            with self.subTest(resolution=bad):
                code, err = self.load_code(self.board(self.owner(resolution=bad)))
                self.assertEqual(code, 2, err)
                self.assertIn("resolution", err)
                self.assertIn("OWNER-1", err)
        for good in render_roadmap.RESOLUTIONS:
            with self.subTest(resolution=good):
                self.assertEqual(self.load_code(self.board(self.owner(resolution=good)))[0], 0)

    def test_a1_a_resolution_closes_the_ask_whatever_the_note_says(self) -> None:
        data = self.board(self.owner(notes="waits for #123 until it ships", resolution="refused"))
        self.assertNotIn("OWNER-1", self.owed(data))
        self.assertIn("- OWNER-1 (P3, owner ask, refused): waits for #123 until it ships", render_roadmap.render(data))

    def test_a1_a_null_resolution_is_absent_and_the_ask_is_owed(self) -> None:
        self.assertIn("OWNER-1", self.owed(self.board(self.owner(resolution=None))))

    def test_a1_the_renderer_holds_no_terminal_word_list(self) -> None:
        source = SCRIPT.read_text(encoding="utf-8")
        for gone in ("TERMINAL_PARK_RXS", "_terminal_park", "_CONDITION_RX", "superseded\\s+by"):
            self.assertNotIn(gone, source)

    # A2 (introduced, major): fractional seconds are exact, with no Decimal context.
    def test_a2_a_19_digit_fraction_is_not_rounded_into_the_next_day(self) -> None:
        data = self.board(self.owner(pinned_utc="2026-10-22T00:00:00.0000000000000000001Z"))
        self.assertIn("- OWNER-1 (P3, product): parked 0 d (since 2026-10-22)", self.owed(data))

    def test_a2_instants_order_newest_stamp_and_utc_day_are_exact_at_any_length(self) -> None:
        tiny, tinier = "2026-10-22T08:00:00.00000000000000000000000000002Z", "2026-10-22T08:00:00.00000000000000000000000000001Z"
        self.assertGreater(render_roadmap._instant(tiny), render_roadmap._instant(tinier))
        self.assertGreater(render_roadmap._instant(tinier), render_roadmap._instant("2026-10-22T08:00:00Z"))
        data = synthetic(0, 0, 0)
        data["rows"] += [row("A-NEWER", "queued", tiny), row("Z-OLDER", "queued", tinier)]
        self.assertEqual(table_cards(render_roadmap.render(data)), ["Z-OLDER", "A-NEWER"])
        self.assertEqual(render_roadmap._landed_stamp(row("L", "merged", tinier, pinned_utc=tiny)), tiny)
        self.assertEqual(render_roadmap._utc_day("2026-10-22T23:59:59." + "9" * 40 + "Z"), date(2026, 10, 22))
        self.assertNotIn("decimal", SCRIPT.read_text(encoding="utf-8").lower().replace("non-decimal", ""))

    def test_a2_the_age_is_floor_of_exact_elapsed_days(self) -> None:
        data = self.board(self.owner(pinned_utc="2026-10-21T00:00:00.0000000000000000001Z"))
        self.assertIn("parked 1 d (since 2026-10-21)", self.owed(data))   # 2 d minus 1e-19 s
        data = self.board(self.owner(pinned_utc="2026-10-21T00:00:00Z"), generated="2026-10-23T00:00:00.0000000000000000001Z")
        self.assertIn("parked 2 d (since 2026-10-21)", self.owed(data))

    # A3 (introduced, major): the owner section is capped so docs/roadmap.md stays inside its byte budget.
    def adversary_a3_board(self, n: int = 112) -> dict:
        rows = [row("OWNER-%03d" % i, "parked", "2026-10-20T00:00:00Z", kind="hub-tooling", origin="owner",
                    notes="x" * (100 if i < n - 1 else 64)) for i in range(n)]
        return self.board(*rows)

    def test_a3_112_parked_owner_rows_with_100_char_notes_fit_the_budget(self) -> None:
        text = render_roadmap.render(self.adversary_a3_board())
        self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
        owed = between_headings(text, "## Parked owner asks", "## Parked with reason")
        self.assertEqual(sum(1 for l in owed.splitlines() if l.startswith("- OWNER-")), render_roadmap.OWNER_LIST_MAX)
        self.assertIn("- ... and %d more owner asks parked (card-queue.json)" % (112 - render_roadmap.OWNER_LIST_MAX), owed)

    def test_a3_the_cap_keeps_the_longest_parked_rows(self) -> None:
        rows = [self.owner("OWNER-%03d" % i, stamp="2026-10-%02dT00:00:00Z" % (1 + i % 20)) for i in range(30)]
        owed = self.owed(self.board(*rows))
        listed = [l.split()[1] for l in owed.splitlines() if l.startswith("- OWNER-")]
        expect = sorted(rows, key=lambda r: (r["source_ledger_stamp"], r["priority"], r["card"]))[:render_roadmap.OWNER_LIST_MAX]
        self.assertEqual(listed, [r["card"] for r in expect])
        self.assertIn("- ... and 5 more owner asks parked (card-queue.json)", owed)

    def test_a3_at_the_cap_no_more_line_is_written(self) -> None:
        owed = self.owed(self.adversary_a3_board(render_roadmap.OWNER_LIST_MAX))
        self.assertNotIn("more owner asks parked", owed)

    def test_a3_sibling_open_owner_asks_of_another_kind_are_capped_too(self) -> None:
        rows = [row("OWNER-%03d" % i, "queued", "2026-10-20T00:00:00Z", kind="hub-tooling", origin="owner", notes="x" * 100)
                for i in range(400)]
        rows.append(row("PRODUCT-1", "queued", "2026-10-21T00:00:00Z"))
        text = render_roadmap.render(self.board(*rows))
        self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
        cards = table_cards(text)
        self.assertIn("PRODUCT-1", cards)   # a product row is never dropped
        self.assertEqual(sum(1 for c in cards if c.startswith("OWNER-")), render_roadmap.OWNER_LIST_MAX)
        self.assertIn("| - | ... and %d more open owner asks of another kind (card-queue.json) | - | - | - | - |"
                      % (400 - render_roadmap.OWNER_LIST_MAX), text)
        self.assertIn("product+playback open: 401 (incl. 400 owner asks of another kind)", text)

    def test_a3_sibling_resolved_owner_asks_of_another_kind_are_one_line(self) -> None:
        rows = [row("OWNER-%03d" % i, "parked", "2026-10-20T00:00:00Z", kind="factory", origin="owner", notes="x" * 140,
                    resolution=render_roadmap.RESOLUTIONS[i % 5]) for i in range(400)]
        text = render_roadmap.render(self.board(*rows))
        self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
        self.assertIn("- 400 owner asks of another kind are closed with a resolution "
                      "(done 80, duplicate 80, superseded 80, no_go 80, refused 80; card-queue.json)", text)


class R2Pass4Tests(R2AdversaryTests):
    """r2 pass 4 (review-adversary-OWNER-ASK-PARK-GUARD-1-r2-72580ab2): A1-A4, A6, A7 introduced; A5 (pre-existing) fixed with them.
    The class fix: a row the renderer cannot read exactly is bad input (exit 2), and owner lines never push the file over budget."""

    def assert_rejected(self, data: dict, *needles: str) -> None:
        code, err = self.load_code(data)
        self.assertEqual(code, 2, err)
        for needle in needles:
            self.assertIn(needle, err)

    def test_p4_a1_an_overlong_fraction_is_bad_input_not_a_crash(self) -> None:
        self.assert_rejected(self.board(self.owner(pinned_utc="2026-10-22T00:00:00." + "0" * 4300 + "1Z")), "pinned_utc")
        ok = self.board(self.owner(pinned_utc="2026-10-22T00:00:00." + "0" * 99 + "1Z"))
        self.assertEqual(self.load_code(ok)[0], 0)
        self.assertIn("parked 0 d (since 2026-10-22)", self.owed(ok))

    def test_p4_a2_owner_lines_never_push_the_file_over_budget(self) -> None:
        resolved = [row("OWNER-%03d" % i, "parked", "2026-10-20T00:00:00Z", origin="owner", resolution="done", notes="x" * 100)
                    for i in range(140)]
        self.assertLessEqual(render_roadmap._budget_size(render_roadmap.render(self.board(*resolved))), ROADMAP_BUDGET_BYTES)
        self.assertIn("more owner asks closed with a resolution (card-queue.json)", render_roadmap.render(self.board(*resolved)))
        self.assert_rejected(self.board(*[row("OWNER-%03d" % i, "queued", "2026-10-20T00:00:00Z", kind="qa-" + "x" * 800,
                                              origin="owner", notes="x" * 100) for i in range(25)]), "kind")
        big = [row(("O%03d-" % i) + "C" * 115, st, "2026-10-20T00:00:00Z", kind="k" * 40, origin="owner", notes="x" * 300,
                   **({"resolution": "done"} if st == "parked" and i % 2 else {}))
               for i in range(150) for st in ("queued", "parked")]
        big += [row("PRODUCT-%d" % i, "queued", "2026-10-21T00:00:00Z") for i in range(5)]
        big += [row(("P%03d-" % i) + "C" * 115, "parked", "2026-10-20T00:00:00Z", origin="owner", resolution="no_go", notes="x" * 300)
                for i in range(150)]
        text = render_roadmap.render(self.board(*big))
        self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
        for i in range(5):
            self.assertIn("PRODUCT-%d" % i, table_cards(text))   # a product row is never dropped to fit

    def test_p4_a2_the_renderer_and_the_parity_test_share_one_budget(self) -> None:
        self.assertEqual(render_roadmap.ROADMAP_BUDGET_BYTES, ROADMAP_BUDGET_BYTES)

    def test_p4_a3_a_kind_or_card_that_would_split_a_table_row_is_bad_input(self) -> None:
        for kind in ("qa|tooling", "qa\ntooling", "qa\rtooling", "", " lead"):
            with self.subTest(kind=kind):
                self.assert_rejected(self.board(row("OWNER-1", "queued", "2026-10-20T00:00:00Z", kind=kind, origin="owner")), "kind")
        for card in ("OWNER|1", "OWNER\n1", "", "C" * 121):
            with self.subTest(card=card):
                self.assert_rejected(self.board(row(card, "queued", "2026-10-20T00:00:00Z", kind="hub-tooling", origin="owner")), "card")

    def test_p4_a4_a_non_string_card_is_bad_input(self) -> None:
        for card in ([], {}, {"id": "x"}, 1, 1.5, True):
            with self.subTest(card=card):
                self.assert_rejected(self.board(row(card, "queued", "2026-10-20T00:00:00Z", kind="hub-tooling"),
                                                row("OWNER-2", "queued", "2026-10-20T00:00:00Z", kind="hub-tooling")), "card")

    def test_p4_a6_a_window_before_year_1_is_bad_input(self) -> None:
        self.assert_rejected(self.board(generated="0001-01-07T00:30:00+01:00"), "generated_utc")
        self.assertEqual(self.load_code(self.board(generated="0001-01-07T00:30:00Z"))[0], 0)

    def test_p4_a7_a_stamp_outside_the_utc_date_range_is_bad_input(self) -> None:
        self.assert_rejected(self.board(row("Q-1", "queued", "9999-12-31T23:30:00-01:00"), generated="9999-12-31T12:00:00Z"),
                             "source_ledger_stamp")
        self.assert_rejected(self.board(row("Q-1", "queued", "0001-01-01T00:30:00+01:00")), "source_ledger_stamp")

    def test_p4_a5_an_impossible_clock_is_bad_input(self) -> None:
        for stamp in ("2026-10-20T99:99:99Z", "2026-10-20T24:00:00Z", "2026-10-20T23:60:00Z", "2026-10-20T23:59:60Z",
                      "2026-10-20T10:00:00+24:00", "2026-10-20T10:00:00+05:60", "2026-10-20T10:00:00Z junk", "2026-10-20 junk"):
            with self.subTest(stamp=stamp):
                self.assert_rejected(self.board(row("Q-1", "merged", stamp)), "source_ledger_stamp")
        for stamp in ("2026-10-20", "2026-10-20T10:00Z", "2026-10-20 10:00:00", "2026-10-20T10:00:00.5+05:30"):
            with self.subTest(stamp=stamp):
                self.assertEqual(self.load_code(self.board(row("Q-1", "merged", stamp)))[0], 0)


class R2Pass5Tests(unittest.TestCase):
    """r2 pass 5 (review-adversary-OWNER-ASK-PARK-GUARD-1-r2-e59a30f8) A2/A3: each finding's input."""

    def load_code(self, data: dict) -> int:
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "q.json"
            p.write_text(json.dumps(data), encoding="utf-8")
            with contextlib.redirect_stderr(io.StringIO()):
                try:
                    render_roadmap._load(p)
                    return 0
                except SystemExit as exc:
                    return exc.code

    def board(self, generated: str = "2026-10-23T00:00:00Z", notes: str = "waits for #123") -> dict:
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": generated,
                "rows": [row("OWNER-1", "parked", "2026-10-20T00:00:00Z", kind="hub-tooling", origin="owner", notes=notes)]}

    def test_p5_a2_a_stamp_with_a_carriage_return_or_line_break_is_bad_input(self) -> None:
        for g in ("\r2026-10-23T00:00:00Z", "2026-10-23T00:00:00Z\r", "2026-10-23T00:00:00\nZ", "2026-10-23T00:00:00Z\n", " 2026-10-23T00:00:00Z"):
            with self.subTest(generated=g):
                self.assertEqual(self.load_code(self.board(generated=g)), 2)
        self.assertEqual(self.load_code(self.board()), 0)

    def test_p5_a3_a_lone_surrogate_is_bad_input_not_an_encode_crash(self) -> None:
        self.assertEqual(self.load_code(self.board(notes="\ud800")), 2)
        data = self.board()
        data["scope_notes"] = [{"title": "t", "text": "\udfff"}]
        self.assertEqual(self.load_code(data), 2)


class R3Tests(unittest.TestCase):
    """OWNER-ASK-PARK-GUARD-1 r3: the three open majors of review-adversary-OWNER-ASK-PARK-GUARD-1-r2-6c9167ce, each on its input.
    A1 owner rows add zero bytes once cap 0 is over budget; A2 every string in the queue must be UTF-8; A3 no whitespace in a stamp."""

    STAMP = "2026-10-20T00:00:00Z"
    _boundary_n: "int | None" = None   # boundary_note_length(), derived once

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def board(self, *rows: dict, generated: str = "2026-10-23T00:00:00Z") -> dict:
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": generated, "rows": list(rows)}

    def write(self, data: dict) -> Path:
        p = Path(self.tmp.name) / "q.json"
        p.write_text(json.dumps(data), encoding="utf-8")
        return p

    def load_code(self, data: dict) -> tuple[int, str]:
        p = self.write(data)
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            try:
                render_roadmap._load(p)
                return 0, err.getvalue()
            except SystemExit as exc:
                return exc.code, err.getvalue()

    def check_code(self, data: dict) -> int:
        """main --check on an existing stale output: must return a status (2 for bad input), never raise."""
        p = self.write(data)
        out = Path(self.tmp.name) / "roadmap.md"
        out.write_bytes(b"stale\n")
        with contextlib.redirect_stderr(io.StringIO()):
            try:
                return render_roadmap.main(["--card-queue", str(p), "--out", str(out), "--check"])
            except SystemExit as exc:
                return exc.code

    # A1 (introduced, major): at cap 0 the owner count lines, the "(incl. N ...)" suffix and the owner stats still added bytes.
    def boundary_note_length(self) -> int:
        """The longest scope note that keeps the 300-product-row board within 2 bytes of the budget as the budget is measured (r4: the
        CRLF form). Before r4 the note was 700 characters, which put the LF text at 19998 bytes; derived now, not hard-coded."""
        if R3Tests._boundary_n is not None:
            return R3Tests._boundary_n
        rows = [row("PRODUCT-%03d" % i, "queued", self.STAMP) for i in range(300)]
        data = self.board(*rows)

        def size(n: int) -> int:
            data["scope_notes"] = [{"title": "S", "text": "x" * n}]
            return render_roadmap._budget_size(render_roadmap.render(data))

        n = 700 - max(0, size(700) - (ROADMAP_BUDGET_BYTES - 2))
        while size(n) > ROADMAP_BUDGET_BYTES - 2:
            n -= 1
        while size(n + 1) <= ROADMAP_BUDGET_BYTES - 2:
            n += 1
        R3Tests._boundary_n = n
        return n

    def a1_board(self, *extra: dict) -> dict:
        rows = [row("PRODUCT-%03d" % i, "queued", self.STAMP) for i in range(300)]
        data = self.board(*rows, *extra)
        data["scope_notes"] = [{"title": "S", "text": "x" * self.boundary_note_length()}]
        return data

    def size(self, data: dict) -> int:
        return render_roadmap._budget_size(render_roadmap.render(data))   # r4: the CRLF form, the larger one the budget is held to

    def test_a1_the_adversary_baseline_is_at_the_boundary(self) -> None:
        base = self.size(self.a1_board())
        self.assertLessEqual(base, ROADMAP_BUDGET_BYTES)
        self.assertGreaterEqual(base, ROADMAP_BUDGET_BYTES - 40)   # within one owner line of the budget, as the pass built it

    def test_a1_one_owner_ask_never_pushes_a_boundary_board_over_budget(self) -> None:
        variants = {
            "parked-tooling": row("OWNER-1", "parked", self.STAMP, kind="hub-tooling", origin="owner", notes="waiting"),
            "queued-tooling": row("OWNER-1", "queued", self.STAMP, kind="hub-tooling", origin="owner", notes="waiting"),
            "resolved-product": row("OWNER-1", "parked", self.STAMP, origin="owner", notes="waiting", resolution="done"),
            "resolved-tooling": row("OWNER-1", "parked", self.STAMP, kind="hub-tooling", origin="owner", notes="waiting",
                                    resolution="done"),
            "owed-product": row("OWNER-1", "parked", self.STAMP, origin="owner", notes="waiting"),
        }
        for name, owner in variants.items():
            with self.subTest(variant=name):
                text = render_roadmap.render(self.a1_board(owner))
                self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
                self.assertNotIn("owner ask", after_heading(before_heading(text, "## Parked owner asks"), "## Drain"))   # no (incl. ...) suffix
                self.assertNotIn("more owner asks", text)
                self.assertEqual(sum(1 for c in table_cards(text) if c.startswith("PRODUCT-")), 300)   # product rows never drop

    def test_a1_many_owner_asks_of_every_shape_add_zero_bytes_past_cap_0(self) -> None:
        owners = []
        for i in range(60):
            owners += [row("OT-%03d" % i, "queued", "2026-10-21T00:00:00Z", kind="hub-tooling", origin="owner", notes="n" * 100),
                       row("PT-%03d" % i, "parked", "2026-10-21T00:00:00Z", kind="factory", origin="owner", notes="n" * 100),
                       row("RT-%03d" % i, "parked", "2026-10-21T00:00:00Z", kind="factory", origin="owner", resolution="done"),
                       row("RP-%03d" % i, "parked", "2026-09-01T00:00:00Z", origin="owner", resolution="no_go"),
                       row("PP-%03d" % i, "parked", "2026-09-01T00:00:00Z", origin="owner", notes="n" * 100)]
        self.assertLessEqual(self.size(self.a1_board(*owners)), self.size(self.a1_board()))

    def test_a1_the_collapsed_owner_line_is_no_longer_than_the_placeholder(self) -> None:
        self.assertLessEqual(len(render_roadmap.OWNER_COLLAPSED_LINE), len("- (no owner ask is parked)"))
        text = render_roadmap.render(self.a1_board(row("OWNER-1", "parked", self.STAMP, kind="hub-tooling", origin="owner")))
        owed = between_headings(text, "## Parked owner asks", "## Parked with reason")
        self.assertEqual([l for l in owed.splitlines() if l], [render_roadmap.OWNER_COLLAPSED_LINE])

    def test_a1_a_board_that_fits_still_lists_its_owner_asks(self) -> None:
        text = render_roadmap.render(self.board(row("OWNER-1", "parked", self.STAMP, kind="hub-tooling", origin="owner")))
        self.assertIn("- OWNER-1 (P3, hub-tooling): parked 3 d", text)
        self.assertNotIn(render_roadmap.OWNER_COLLAPSED_LINE, text)

    def test_a1_distinguish_queued_product_kind_owner_asks_are_product_rows(self) -> None:
        # The DISTINGUISH variant: queued owner asks of kind product were product rows before this card too, so they are listed.
        asks = [row("OP-%03d" % i, "queued", self.STAMP, origin="owner") for i in range(400)]
        cards = table_cards(render_roadmap.render(self.a1_board(*asks)))
        self.assertEqual(sum(1 for c in cards if c.startswith("OP-")), 400)

    # A2 (introduced, major): a lone surrogate anywhere in the queue is bad input (exit 2), never an encode crash.
    def a2_owner(self, **extra) -> dict:
        state = extra.pop("state", "queued")   # row() takes state positionally
        return row("OWNER-1", state, self.STAMP, origin="owner", **extra)

    def test_a2_a_lone_surrogate_in_state_or_order_chain_is_bad_input(self) -> None:
        cases = {
            "state": self.a2_owner(state="\ud800"),
            "order_chain.chain": self.a2_owner(order_chain={"chain": "\ud800", "index": 1}),
            "order_chain.predecessor": self.a2_owner(order_chain={"chain": "c", "index": 1, "predecessor": "\ud800"}),
        }
        for name, r in cases.items():
            with self.subTest(field=name):
                self.assertEqual(self.load_code(self.board(r))[0], 2)
                self.assertEqual(self.check_code(self.board(r)), 2)

    def test_a2_a_lone_surrogate_anywhere_in_the_queue_is_bad_input(self) -> None:
        def nest(data: dict) -> dict:
            return data
        cases = []
        d = self.board(self.a2_owner(extra_field="\udfff")); cases.append(("row value", d))
        d = self.board(self.a2_owner(**{"\ud800key": "v"})); cases.append(("row key", d))
        d = self.board(self.a2_owner(tags=["ok", {"deep": ["\ud801"]}])); cases.append(("nested list", d))
        d = self.board(self.a2_owner()); d["comment"] = "\udc00"; cases.append(("top-level value", d))
        d = self.board(self.a2_owner()); d["\udc00"] = 1; cases.append(("top-level key", d))
        d = self.board(self.a2_owner()); d["scope_notes"] = [{"title": "t", "text": "x", "by": "\ud800"}]; cases.append(("scope note", d))
        d = self.board(self.a2_owner(notes="\ud800")); cases.append(("notes", d))
        for name, data in cases:
            with self.subTest(where=name):
                code, err = self.load_code(nest(data))
                self.assertEqual(code, 2, err)
                self.assertIn("UTF-8", err)
                self.assertEqual(self.check_code(data), 2)

    def test_a2_valid_unicode_text_still_loads(self) -> None:
        self.assertEqual(self.load_code(self.board(self.a2_owner(notes="café \U0001f600", state="queued")))[0], 0)

    # A3 (introduced, major): no whitespace inside or around a stamp except the one T-or-space date/time separator.
    BAD_STAMPS = ("2026-10-20T00:00:00\rZ", "2026-10-20T00:00:00\tZ", "2026-10-20T00:00:00\vZ", "2026-10-20T00:00:00\fZ",
                  "2026-10-20T00:00:00 Z", "2026-10-20T00:00:00 ", "2026-10-20T00:00:00\r", "2026-10-20T00:00\tZ",
                  "2026-10-20T00:00:00\r+01:00", "2026-10-20T00:00:00.5 Z", "2026-10-20  00:00:00Z", "2026-10-20 00:00:00 Z")

    def test_a3_whitespace_in_every_stamp_field_is_bad_input(self) -> None:
        for stamp in self.BAD_STAMPS:
            for field in ("generated_utc", "source_ledger_stamp", "pinned_utc", "merged_utc"):
                with self.subTest(field=field, stamp=stamp):
                    if field == "generated_utc":
                        data = self.board(row("Q-1", "queued", self.STAMP), generated=stamp.replace("2026-10-20", "2026-10-23"))
                    elif field == "source_ledger_stamp":
                        data = self.board(row("Q-1", "merged", stamp))
                    else:
                        data = self.board(row("Q-1", "merged", self.STAMP, **{field: stamp}))
                    code, err = self.load_code(data)
                    self.assertEqual(code, 2, err)
                    self.assertIn(field, err)

    def test_a3_the_adversary_generated_utc_never_renders_a_carriage_return(self) -> None:
        for g in ("2026-10-23T00:00:00\rZ", "2026-10-23T00:00:00 "):
            with self.subTest(generated=g):
                self.assertEqual(self.load_code(self.board(generated=g))[0], 2)

    def test_a3_the_stamp_problem_names_whitespace(self) -> None:
        for stamp in self.BAD_STAMPS:
            with self.subTest(stamp=stamp):
                self.assertTrue(render_roadmap._stamp_problem(stamp))

    def test_a3_the_one_separator_and_plain_stamps_still_load(self) -> None:
        for stamp in ("2026-10-20 00:00:00Z", "2026-10-20 00:00:00", "2026-10-20T00:00Z", "2026-10-20T00:00:00.5+05:30", "2026-10-20"):
            with self.subTest(stamp=stamp):
                self.assertEqual(self.load_code(self.board(row("Q-1", "merged", stamp, pinned_utc=stamp)))[0], 0)

    def test_a3_instant_reads_the_stamp_as_written(self) -> None:
        self.assertIsNone(render_roadmap._STAMP_RX.fullmatch("2026-10-20T00:00:00 Z"))
        self.assertEqual(render_roadmap._instant("2026-10-20 00:00:00+01:00"), render_roadmap._instant("2026-10-19T23:00:00Z"))


class R3Pass7Tests(R3Tests):
    """r3 pass 7 (review-adversary-OWNER-ASK-PARK-GUARD-1-r3-9b0c0786) A1-A3, each on its input."""

    # A1: in the collapsed state a closed owner ask (parked or merged, any kind) must not reach the drain counts either.
    def p7_board(self, *extra: dict) -> dict:
        data = self.a1_board(*extra)
        data["scope_notes"] = [{"title": "S", "text": "x" * (self.boundary_note_length() + 1)}]
        return data

    def p7_owners(self, **extra) -> list:
        return [row("OWNER-%d-%03d" % (day, i), extra.get("state", "parked"), "2026-10-%02dT00:00:00Z" % day, origin="owner",
                    **{k: v for k, v in extra.items() if k != "state"}) for day in range(17, 24) for i in range(100)]

    def test_p7_a1_closed_product_owner_asks_add_no_count_digit_when_collapsed(self) -> None:
        base = self.size(self.p7_board())
        self.assertLessEqual(base, ROADMAP_BUDGET_BYTES)
        for name, extra in {"parked product": {}, "parked playback resolved": {"kind": "playback", "resolution": "done"},
                            "merged product": {"state": "merged", "merged_utc": "2026-10-22T00:00:00Z"}}.items():
            with self.subTest(variant=name):
                self.assertLessEqual(self.size(self.p7_board(*self.p7_owners(**extra))), base)

    # A2: a line break or pipe in a table cell would forge a card row; such text is bad input (exit 2).
    FORGE = "C\n| 3 | FORGED | product | queued | 2026-10-20 | - |\n"

    def p7_owner(self, **extra) -> dict:
        state = extra.pop("state", "queued")
        return row("OWNER-1", state, self.STAMP, kind="hub-tooling", origin="owner", **extra)

    def test_p7_a2_a_multiline_or_piped_table_cell_is_bad_input(self) -> None:
        for payload in (self.FORGE, "a|b", "a\rb", "a\tb", "a b", "a\x1bb", "x" * 121):
            cases = {"state": self.p7_owner(state=payload),
                     "order_chain.chain": self.p7_owner(order_chain={"chain": payload, "index": 1}),
                     "order_chain.predecessor": self.p7_owner(order_chain={"chain": "c", "index": 1, "predecessor": payload})}
            for field, r in cases.items():
                with self.subTest(field=field, payload=payload[:12]):
                    code, err = self.load_code(self.board(r))
                    self.assertEqual(code, 2, err)
                    self.assertIn(field.split(".")[0], err)

    def test_p7_a2_the_forged_row_never_renders(self) -> None:
        data = self.board(self.p7_owner(order_chain={"chain": self.FORGE, "index": 1}))
        self.assertEqual(self.check_code(data), 2)

    def test_p7_a2_a_non_string_state_is_bad_input(self) -> None:
        for state in ({"|": 1}, ["queued"], 3):
            with self.subTest(state=state):
                self.assertEqual(self.load_code(self.board(self.p7_owner(state=state)))[0], 2)

    def test_p7_a2_sibling_a_multiline_scope_note_is_bad_input(self) -> None:
        for key in ("title", "text"):
            with self.subTest(key=key):
                data = self.board(self.p7_owner())
                note = {"title": "t", "text": "x"}
                note[key] = "a\n| 3 | FORGED | product | queued | 2026-10-20 | - |"
                data["scope_notes"] = [note]
                self.assertEqual(self.load_code(data)[0], 2)

    def test_p7_a2_live_shaped_cells_still_load(self) -> None:
        r = self.p7_owner(state="pr-open", order_chain={"chain": "ORDER-20261016T035244Z", "index": 2, "predecessor": "CPU-17V9-FPS-GAP-AB-1"})
        self.assertEqual(self.load_code(self.board(r))[0], 0)

    # A3: rows whose sort keys tie (duplicate ids, equal instants) render the same whatever their input order.
    def test_p7_a3_input_row_order_does_not_change_the_output(self) -> None:
        for state in ("queued", "parked"):
            with self.subTest(state=state):
                a = row("SAME", state, "2026-10-20T00:00:00Z", order_chain={"chain": "A", "index": 1}, notes="a")
                b = row("SAME", state, "2026-10-20T01:00:00+01:00", order_chain={"chain": "B", "index": 1}, notes="b")
                self.assertEqual(render_roadmap.render(self.board(a, b)), render_roadmap.render(self.board(b, a)))
        a = row("SAME", "parked", "2026-10-20T00:00:00Z", origin="owner", notes="a")
        b = row("SAME", "parked", "2026-10-20T01:00:00+01:00", origin="owner", notes="b")
        self.assertEqual(render_roadmap.render(self.board(a, b)), render_roadmap.render(self.board(b, a)))


class R4DepthTests(unittest.TestCase):
    """OWNER-ASK-PARK-GUARD-1 r4: r3 OPEN A1 (review-adversary-OWNER-ASK-PARK-GUARD-1-r3-6739295e). A row with an extra field nested
    thousands of arrays deep passed _load and then raised RecursionError in json.dumps (_canonical and its siblings). Past
    MAX_NESTING levels the queue is bad input: exit 2 with a typed message, never a traceback."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def deep_text(self, depth: int, **row_extra: str) -> str:
        """The adversary's exact input shape, written as text (json.dumps itself cannot serialise it)."""
        extra = "".join(',"%s":%s' % (k, v) for k, v in row_extra.items())
        return ('{"schema":"mlv-app/card-queue/v1","generated_utc":"2026-10-23","rows":[{"card":"X","kind":"product","priority":1,'
                '"state":"queued","source_ledger_stamp":"2026-10-20"%s,"extra":%s0%s}]}' % (extra, "[" * depth, "]" * depth))

    def write_text(self, text: str) -> Path:
        p = Path(self.tmp.name) / "q.json"
        p.write_text(text, encoding="utf-8")
        return p

    def load_code(self, text: str) -> tuple[int, str]:
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            try:
                render_roadmap._load(self.write_text(text))
                return 0, err.getvalue()
            except SystemExit as exc:
                return exc.code, err.getvalue()

    def main_code(self, text: str, *flags: str) -> tuple[int, str]:
        """main on the text: a status (never an exception, RecursionError included)."""
        p = self.write_text(text)
        out = Path(self.tmp.name) / "roadmap.md"
        out.write_bytes(b"stale\n")
        err = io.StringIO()
        with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
            try:
                return render_roadmap.main(["--card-queue", str(p), "--out", str(out), *flags]), err.getvalue()
            except SystemExit as exc:
                return exc.code, err.getvalue()

    def test_a1_a_deeply_nested_extra_field_is_bad_input_not_a_recursion_error(self) -> None:
        for depth in (render_roadmap.MAX_NESTING + 5, 3000, 5000):
            with self.subTest(depth=depth):
                code, err = self.load_code(self.deep_text(depth))
                self.assertEqual(code, 2, err)
                self.assertIn("nests", err)

    def test_a1_every_entry_point_returns_a_status_on_the_adversary_input(self) -> None:
        for state in ("queued", "parked"):
            text = self.deep_text(5000).replace('"state":"queued"', '"state":"%s"' % state)
            for flags in (("--check",), (), ("--drain-line",)):
                with self.subTest(state=state, flags=flags):
                    code, err = self.main_code(text, *flags)
                    self.assertEqual(code, 2, err)

    def test_a1_the_owner_origin_variant_is_bad_input_too(self) -> None:
        code, err = self.main_code(self.deep_text(5000, origin='"owner"'), "--check")
        self.assertEqual(code, 2, err)

    def test_a1_json_that_python_itself_cannot_parse_that_deep_is_bad_input(self) -> None:
        for depth in (20000, 100000):
            with self.subTest(depth=depth):
                code, err = self.load_code(self.deep_text(depth))
                self.assertEqual(code, 2, err)

    def test_a1_a_deep_chain_of_objects_is_bounded_too(self) -> None:
        deep_obj = '{"k":' * 5000 + "0" + "}" * 5000
        text = self.deep_text(1).replace('"extra":[0]', '"extra":' + deep_obj)
        code, err = self.load_code(text)
        self.assertEqual(code, 2, err)
        self.assertIn("nests", err)

    def test_a1_the_bound_is_exact(self) -> None:
        base = 3   # the queue object, its rows list and the row object take three levels before the extra field
        at_bound = self.deep_text(render_roadmap.MAX_NESTING - base)
        self.assertEqual(self.load_code(at_bound)[0], 0)
        code, err = self.main_code(at_bound, "--check")
        self.assertEqual(code, 1, err)   # the stale output differs: a comparison status, not an error
        self.assertEqual(self.load_code(self.deep_text(render_roadmap.MAX_NESTING - base + 1))[0], 2)

    def test_a1_live_shaped_rows_are_nowhere_near_the_bound(self) -> None:
        self.assertEqual(self.load_code(json.dumps(load_fixture()))[0], 0)
        self.assertLessEqual(render_roadmap.MAX_NESTING, 100)   # a bound that would not stop the 3,000-deep input is no bound


# ROADMAP-RENDER-CHECK-CI-1: the one deliberate difference from fork/master's header below is the freshness sentence. Master said "The hub checks
# freshness with `--check`." (40 bytes; no caller runs it). The pinned copy says the true thing in the SAME 40 bytes, so every byte count the
# window tests pin (19999, 20000, 19989 ...) still means "master's size".
# (r5, review-pr835-opus-r4 blocker + hardening) master's renderer, embedded as it stood on fork/master before this card. The budget
# window tests measure "fits at base" against THIS copy, never against the renderer under test: a change to the shared header or to
# any other shared text moves the new renderer and this copy apart, which turns them red. Stamps in these boards are plain Z-stamps,
# where master's string sort and the new instant sort agree.
MASTER_HEADER = """\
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


def master_render(data: dict) -> str:
    """fork/master's render_roadmap.render, verbatim apart from inlined helpers (_day, _landed_stamp, _stats, _note, _drain_line)."""
    import re as _re
    from datetime import datetime as _dt, timedelta as _td
    kinds = ("product", "playback")
    closed = ("merged", "parked")
    declared = _re.compile(r"declared@(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ)")

    def day(stamp: str) -> date:
        return _dt.strptime(stamp[:10], "%Y-%m-%d").date()

    def landed_stamp(r: dict) -> str:
        if r.get("merged_utc"):
            return r["merged_utc"]
        stamps = [r["source_ledger_stamp"]]
        if r.get("pinned_utc"):
            stamps.append(r["pinned_utc"])
        stamps += declared.findall(r.get("evidence") or "")
        return max(stamps)

    def sort_key(r: dict) -> tuple:
        # r10 A2: master's key plus the canonical row as the last key, the one deliberate difference (master left fully tied rows in input order)
        return (r["priority"], r["source_ledger_stamp"], r["card"], json.dumps(r, sort_keys=True, ensure_ascii=True))

    def chain(r: dict) -> str:
        oc = r.get("order_chain")
        if not oc:
            return "-"
        pred = oc.get("predecessor")
        return "%s #%s %s" % (oc["chain"], oc["index"], "after " + pred if pred else "first")

    def note(r: dict) -> str:
        text = " ".join((r.get("notes") or "").split())
        if not text:
            return "(no note)"
        return text if len(text) <= 140 else text[:137] + "..."

    def drain_line(open_n: int, landed_n: int, queued_n: int) -> str:
        if open_n == 0:
            return "product is drained (0 open)"
        if queued_n >= landed_n:
            return "does not drain (queued >= landed)"
        net = landed_n - queued_n
        return "at the 7-day mean, product drains in %d days" % (-(-open_n * 7 // net))

    rows = [r for r in data["rows"] if r["kind"] in kinds]
    open_rows = sorted((r for r in rows if r["state"] not in closed), key=sort_key)
    parked = sorted((r for r in rows if r["state"] == "parked"), key=sort_key)
    last = day(data["generated_utc"])
    days = [last - _td(days=6 - i) for i in range(7)]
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
    scope = []
    for n in data.get("scope_notes") or []:
        scope += ["**%s.** %s" % (n["title"], n["text"]), ""]
    out = [MASTER_HEADER, "generated_from: %s" % data["generated_utc"], "", "## Open product and playback cards", "", *scope]
    out.append("| P | card | kind | state | queued since | order_chain |")
    out.append("|---|---|---|---|---|---|")
    for r in open_rows:
        out.append("| %s | %s | %s | %s | %s | %s |" % (
            r["priority"], r["card"], r["kind"], r["state"], r["source_ledger_stamp"][:10], chain(r)))
    if not open_rows:
        out.append("| - | (none open) | - | - | - | - |")
    out += ["", "## Drain", "", "product+playback open: %d" % len(open_rows),
            "", "Window: the %d UTC days ending %s (the last day is partial)." % (7, last.isoformat()),
            "Landed = merged rows by `merged_utc` when the row has one, else by the newest stamp "
            "(approximate: a lower bound on the merge time, not a measurement); "
            "queued = rows of any state by `source_ledger_stamp`.", "",
            "| day (UTC) | landed | queued |", "|---|---|---|"]
    for d in days:
        out.append("| %s | %d | %d |" % (d.isoformat(), landed[d], queued[d]))
    out.append("| total | %d | %d |" % (landed_total, queued_total))
    out += ["", drain_line(len(open_rows), landed_total, queued_total), "", "## Parked with reason", "", *scope]
    for r in parked:
        out.append("- %s (P%s): %s" % (r["card"], r["priority"], note(r)))
    if not parked:
        out.append("- (none parked)")
    return "\n".join(out) + "\n"


class R5BaseWindowTests(unittest.TestCase):
    """OWNER-ASK-PARK-GUARD-1 r5 (review-pr835-opus-r4 blocker): the last tier claims master's output, so a product-only board that fit the
    20000-byte budget on master must fit here and, in the window where every owner-aware tier is over, be master's file byte for byte."""

    STAMP = "2026-10-20T00:00:00Z"

    def board(self, note_len: int, *extra: dict) -> dict:
        rows = [row("PRODUCT-%03d" % i, "queued", self.STAMP) for i in range(300)]
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-10-23T00:00:00Z", "rows": rows + list(extra),
                "scope_notes": [{"title": "S", "text": "x" * note_len}]}

    def sweep(self) -> list[int]:
        """Note lengths whose board fits at master and is over budget as the new renderer's collapsed tier (header and owner section)."""
        found = []
        for n in range(300, 900):
            data = self.board(n)
            if (render_roadmap._budget_size(master_render(data)) <= ROADMAP_BUDGET_BYTES
                    and render_roadmap._budget_size(render_roadmap._render(data, 0, collapsed=True)) > ROADMAP_BUDGET_BYTES):
                found.append(n)
        return found

    def test_the_base_renderer_copy_matches_master_on_a_plain_board(self) -> None:
        # the embedded copy is the oracle: pin it to the renderer on a board where the owner features add nothing
        data = load_fixture()
        data["rows"] = [r for r in data["rows"] if r.get("origin") != "owner" and r["kind"] in ("product", "playback")]
        self.assertEqual(render_roadmap._render_base(data), master_render(data))

    def test_a_board_that_fit_at_master_still_fits_and_is_master_s_file(self) -> None:
        window = self.sweep()
        self.assertTrue(window, "the window master fit and the owner-aware tiers did not must exist for this test to mean anything")
        for n in window:
            data = self.board(n)
            with self.subTest(note_len=n):
                text = render_roadmap.render(data)
                self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
                self.assertEqual(text, master_render(data))

    def test_every_board_that_fit_at_master_fits_here(self) -> None:
        for n in range(300, 900):
            data = self.board(n)
            if render_roadmap._budget_size(master_render(data)) <= ROADMAP_BUDGET_BYTES:
                with self.subTest(note_len=n):
                    self.assertLessEqual(render_roadmap._budget_size(render_roadmap.render(data)), ROADMAP_BUDGET_BYTES)

    def owner_variants(self) -> dict[str, tuple]:
        """Owner rows of a tooling kind (master never counted them): none, parked (owed), resolved, queued."""
        stamp = self.STAMP
        return {
            "none": (),
            "parked": (row("OWNER-P", "parked", stamp, kind="hub-tooling", origin="owner", notes="waiting"),),
            "resolved": (row("OWNER-R", "parked", stamp, kind="hub-tooling", origin="owner", notes="done", resolution="done"),),
            "queued": (row("OWNER-Q", "queued", stamp, kind="hub-tooling", origin="owner"),),
        }

    def test_r6_the_b596_board_is_master_s_file_with_every_owner_row_shape(self) -> None:
        # review-pr835-opus-r4 / review-pr835-sol-r4 blocker repro (sol INV-11): 300 queued product rows and one 596-char scope note
        # fit at master (19999 CRLF bytes) and rendered 20089 at 08a1edd4, the bare tier having carried the longer owner-aware header.
        base = self.board(596)
        self.assertEqual(render_roadmap._budget_size(master_render(base)), 19999)
        for name, extra in self.owner_variants().items():
            data = self.board(596, *extra)
            with self.subTest(owner_rows=name):
                text = render_roadmap.render(data)
                self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
                self.assertEqual(text, master_render(base))

    def a1_board(self, closed_owner_kind: str = "product", **closed_extra) -> dict:
        """review-adversary-OWNER-ASK-PARK-GUARD-1-r7-4757a720 A1: 300 product rows (one pr-open) and four merged product rows, two of them
        owner asks. Master has no origin concept and counts all four (drain 525 days); the collapsed tiers dropped the two closed owner asks
        (drain 1050 days), so the bare fallback was 20001 CRLF bytes against master's 20000."""
        stamp = "2026-09-01T00:00:00Z"
        rows = [row("PRODUCT-%03d" % i, "pr-open" if i == 299 else "queued", stamp) for i in range(300)]
        for i in range(4):
            extra = dict(closed_extra) if i >= 2 else {}
            if i >= 2:
                extra["origin"] = "owner"
            rows.append(row("MERGED-%d" % i, "merged", stamp, kind="product" if i < 2 else closed_owner_kind, merged_utc="2026-10-22T00:00:00Z", **extra))
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-10-23T00:00:00Z", "rows": rows,
                "scope_notes": [{"title": "S", "text": "x" * 592}]}

    def test_r7_a1_the_bare_tier_counts_a_closed_product_owner_ask_as_master_does(self) -> None:
        data = self.a1_board()
        self.assertEqual(render_roadmap._budget_size(master_render(data)), ROADMAP_BUDGET_BYTES)
        text = render_roadmap.render(data)
        self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
        self.assertEqual(text, master_render(data))

    def test_r7_a1b_offset_stamps_are_read_as_the_base_read_them_in_the_last_tier(self) -> None:
        # review-adversary-OWNER-ASK-PARK-GUARD-1-r7-a3143544 A1: merged_utc=2026-10-16T23:30:00-01:00 is 2026-10-17 as a UTC instant here and
        # 2026-10-16 as the base's stamp[:10]; the drain line then differed, 19989 CRLF bytes at base and 20001 here. The last tier is the
        # base's algorithm, so it reads days as the base did.
        stamp = "2026-09-01T00:00:00Z"
        rows = [row("PRODUCT-%03d" % i, "queued", stamp) for i in range(300)]
        rows += [row("MERGED-%d" % i, "merged", stamp, merged_utc="2026-10-16T23:30:00-01:00") for i in range(4)]
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-10-23T00:00:00Z", "rows": rows,
                "scope_notes": [{"title": "S", "text": "x" * 593}]}
        self.assertEqual(render_roadmap._budget_size(master_render(data)), 19989)
        text = render_roadmap.render(data)
        self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
        self.assertEqual(text, master_render(data))

    def test_r7_a1b_the_last_tier_is_master_s_file_on_the_fixture_with_odd_stamps(self) -> None:
        data = load_fixture()
        data["rows"] = [r for r in data["rows"] if r["kind"] in ("product", "playback")]
        data["rows"][0] = dict(data["rows"][0], pinned_utc="2026-10-21T23:30:00-01:00", evidence="declared@2026-10-22T00:00:00Z")
        self.assertEqual(render_roadmap._render_base(data), master_render(data))

    def test_r7_a1_any_base_fitting_board_with_product_owner_asks_stays_within_budget(self) -> None:
        # sibling shapes (the finding's siblings): product-kind owner asks that are queued, parked (owed), parked with a resolution or merged
        # are plain product rows to master, so a board that fit at master must fit here whatever the owner-aware tiers do with them
        stamp = self.STAMP
        shapes = {
            "queued": row("OWN-Q", "queued", stamp, origin="owner"),
            "owed": row("OWN-P", "parked", stamp, origin="owner", notes="waiting"),
            "resolved": row("OWN-R", "parked", stamp, origin="owner", notes="done", resolution="done"),
            "merged": row("OWN-M", "merged", stamp, origin="owner", merged_utc="2026-10-22T00:00:00Z"),
        }
        for n in range(300, 900, 5):
            for name, extra in shapes.items():
                data = self.board(n, extra)
                if render_roadmap._budget_size(master_render(data)) <= ROADMAP_BUDGET_BYTES:
                    with self.subTest(note_len=n, owner_ask=name):
                        self.assertLessEqual(render_roadmap._budget_size(render_roadmap.render(data)), ROADMAP_BUDGET_BYTES)

    def test_r6_any_base_fitting_board_plus_owner_rows_stays_within_budget(self) -> None:
        for n in range(300, 900, 7):
            if render_roadmap._budget_size(master_render(self.board(n))) > ROADMAP_BUDGET_BYTES:
                continue
            for name, extra in self.owner_variants().items():
                with self.subTest(note_len=n, owner_rows=name):
                    self.assertLessEqual(render_roadmap._budget_size(render_roadmap.render(self.board(n, *extra))), ROADMAP_BUDGET_BYTES)

    def test_the_header_text_is_master_s_in_the_bare_tier_only(self) -> None:
        data = self.board(100)
        self.assertTrue(render_roadmap._render_base(data).startswith(MASTER_HEADER))
        self.assertFalse(render_roadmap._render(data, 25).startswith(MASTER_HEADER))   # the owner-aware header says owner asks are shown


class R10LastTierTests(unittest.TestCase):
    """OWNER-ASK-PARK-GUARD-1 r10 (review-pr835-sol-r9-20261117T1226Z A1/A2/A3): the last tier (master's algorithm) must keep the owner-reporting
    contract of the tiers above it: budget, a stable order for tied rows, and a documented status (never a traceback) for every accepted input."""

    STAMP = "2026-10-20T00:00:00Z"

    def products(self, n: int = 300) -> list[dict]:
        return [row("PRODUCT-%03d" % i, "queued", self.STAMP) for i in range(n)]

    def data(self, rows: list[dict], note_len: int, generated: str = "2026-10-23T00:00:00Z") -> dict:
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": generated, "rows": rows,
                "scope_notes": [{"title": "S", "text": "x" * note_len}]}

    # A1: 300 product rows + a 596-char scope note are 19999 CRLF bytes at master. 112 closed product-kind owner asks made the last tier 23006.
    def test_a1_closed_product_owner_asks_do_not_push_the_last_tier_over_budget(self) -> None:
        base = self.data(self.products(), 596)
        self.assertEqual(render_roadmap._budget_size(master_render(base)), 19999)
        for resolution in ({}, {"resolution": "done"}):
            owners = [row("OWN-%03d" % i, "parked", self.STAMP, origin="owner", notes="waiting", **resolution) for i in range(112)]
            with self.subTest(resolution=resolution):
                text = render_roadmap.render(self.data(self.products() + owners, 596))
                self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
                self.assertEqual(text, master_render(base))

    def test_a1_the_last_tier_still_counts_closed_owner_asks_when_master_s_file_fits(self) -> None:
        # the r7 A1 contract stays: a board master rendered within budget is master's file, a closed product owner ask counted as master counts it
        owner = row("OWN-1", "parked", self.STAMP, origin="owner", notes="waiting")
        for n in range(520, 620):
            data = self.data(self.products() + [owner], n)
            if (render_roadmap._budget_size(master_render(data)) <= ROADMAP_BUDGET_BYTES
                    and render_roadmap._budget_size(render_roadmap._render(data, 0, collapsed=True)) > ROADMAP_BUDGET_BYTES):
                with self.subTest(note_len=n):
                    self.assertEqual(render_roadmap.render(data), master_render(data))

    # A2: tied rows (same priority, stamp and card) rendered in input order in the last tier; reordering the input made --check report stale.
    def tied(self, state: str, **extra) -> list[dict]:
        return [row("SAME", state, self.STAMP, order_chain={"chain": c, "index": 1, "predecessor": None}, **dict(extra, notes=c.lower()))
                for c in ("A", "B")]

    def test_a2_tied_rows_render_in_one_order_whatever_the_input_order(self) -> None:
        for state, note_len in (("queued", 523), ("parked", 575)):
            tied = self.tied(state)
            fwd = self.data(self.products(298) + tied, note_len)
            rev = self.data(self.products(298) + tied[::-1], note_len)
            with self.subTest(state=state):
                self.assertTrue(render_roadmap.render(fwd).startswith(MASTER_HEADER), "this board must land in the last tier")
                self.assertEqual(render_roadmap.render(fwd), render_roadmap.render(rev))
                self.assertEqual(render_roadmap._render_base(fwd), render_roadmap._render_base(rev))

    def test_a2_untied_rows_keep_master_s_order(self) -> None:
        data = self.data(self.products(), 560)
        data["rows"] = data["rows"][::-1]
        self.assertEqual(render_roadmap._render_base(data), master_render(data))

    # A3: generated_utc 0001-01-06T23:30:00-01:00 is UTC 0001-01-07 (window start 0001-01-01, accepted); the base's textual day, 01-06, minus six days overflows.
    # Pass 2 A1 (adversary r10-ce695fd6): where the base cannot be rendered (A3) and the owner-aware tiers are over budget too, the file must not be
    # written over budget with exit 0 (a board with no product rows at all cannot be "over on product alone"): a typed refusal, exit 2, like _load's.
    def test_a3_an_accepted_year_one_offset_stamp_is_a_status_never_a_traceback(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        q, out = Path(tmp.name) / "q.json", Path(tmp.name) / "roadmap.md"
        for note_len in (8000, 9059):   # fits in an owner-aware tier: written, checked
            q.write_text(json.dumps(self.data([], note_len, "0001-01-06T23:30:00-01:00")), encoding="utf-8")
            with self.subTest(note_len=note_len), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(render_roadmap.main(["--card-queue", str(q), "--out", str(out)]), 0)
                self.assertEqual(render_roadmap.main(["--card-queue", str(q), "--out", str(out), "--check"]), 0)
                self.assertLessEqual(render_roadmap._budget_size(out.read_bytes().decode("utf-8")), ROADMAP_BUDGET_BYTES)
        self.assertIn("0001-01-07", render_roadmap.render(self.data([], 9059, "0001-01-06T23:30:00-01:00")))   # the UTC window the loader validated

    # ROADMAP-RENDER-CHECK-CI-1 r2 (adversary A2, introduced major): a longer full-tier header moved the tier boundary, so a board that fit the
    # owner-aware tier before (19771 CRLF bytes) fell through to the bare tier at 20001 and was read by textual day: four offset-stamped landings
    # (merged 2026-10-16T23:30:00-01:00 = UTC 2026-10-17) vanished. Class: a header edit that is not budget-neutral in the full tier.
    def test_a2_the_header_fix_does_not_move_a_near_budget_board_into_the_bare_tier(self) -> None:
        rows = [row("PRODUCT-%03d" % i, "queued", "2026-09-01T00:00:00Z") for i in range(300)]
        rows += [row("MERGED-%d" % i, "merged", "2026-09-01T00:00:00Z", merged_utc="2026-10-16T23:30:00-01:00") for i in range(4)]
        text = render_roadmap.render(self.data(rows, 406))
        self.assertFalse(text.startswith(MASTER_HEADER), "this board fit the owner-aware tier before the header fix; it must not fall to the bare tier")
        self.assertIn("| 2026-10-17 | 4 | 0 |", text)   # the four landings, on their UTC day
        self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)

    def test_the_full_tier_header_is_budget_neutral_against_the_header_it_replaced(self) -> None:
        # 970 CRLF bytes is what the full header cost before ROADMAP-RENDER-CHECK-CI-1; a different number moves every board's tier boundary.
        self.assertEqual(render_roadmap._budget_size(render_roadmap.HEADER), 970)
        self.assertEqual(render_roadmap._budget_size(render_roadmap.HEADER_BASE), 880)

    def test_pass2_a1_an_over_budget_board_with_no_base_rendering_is_refused_with_exit_2(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        q, out = Path(tmp.name) / "q.json", Path(tmp.name) / "roadmap.md"
        for note_len in (9060, 9061, 12000):
            q.write_text(json.dumps(self.data([], note_len, "0001-01-06T23:30:00-01:00")), encoding="utf-8")
            for extra in ([], ["--check"]):
                err = io.StringIO()
                with self.subTest(note_len=note_len, extra=extra), contextlib.redirect_stderr(err):
                    with self.assertRaises(SystemExit) as caught:
                        render_roadmap.main(["--card-queue", str(q), "--out", str(out), *extra])
                    self.assertEqual(caught.exception.code, 2)
                    self.assertIn("20000", err.getvalue())
                    self.assertFalse(out.exists(), "nothing is written when the board is refused")

    # r11 (review-pr835-sol-r10-20261117T1421Z A1): the last tier printed a displayed resolved product owner park as '- X (P3): waiting', with
    # no owner designation and no resolution, so done, refused and superseded were indistinguishable. Class: a fallback tier that displays an
    # owner park must say what the tiers above it say (`_render`: '- X (P3, owner ask, <resolution>): <note>'), or leave the row out.
    def resolved_park(self, resolution: str) -> dict:
        return row("X", "parked", self.STAMP, origin="owner", resolution=resolution, notes="waiting")

    def test_r11_a1_a_resolved_product_owner_park_in_the_last_tier_keeps_its_resolution(self) -> None:
        for resolution in render_roadmap.RESOLUTIONS:
            data = self.data(self.products() + [self.resolved_park(resolution)], 540)
            with self.subTest(resolution=resolution):
                text = render_roadmap.render(data)
                self.assertTrue(text.startswith(MASTER_HEADER), "this board must land in the last tier")
                self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
                self.assertIn("- X (P3, owner ask, %s): waiting\n" % resolution, text)

    def test_r11_a1_at_the_boundary_a_resolved_owner_park_is_shown_with_its_resolution_or_not_at_all(self) -> None:
        # the repro board (300 queued product rows, a 590-char scope note) is 19989 CRLF bytes at master with the row unlabelled; labelled it
        # is over, so the row is left out (counted nowhere, as the collapsed tier leaves it), never shown without what the hub resolved it as
        for note_len in range(520, 620):
            if render_roadmap._budget_size(master_render(self.data(self.products(), note_len))) > ROADMAP_BUDGET_BYTES:
                continue   # over budget on product rows alone: rendered as they are (pass2 A1), outside this test
            for resolution in ("done", "refused", "superseded"):
                data = self.data(self.products() + [self.resolved_park(resolution)], note_len)
                with self.subTest(note_len=note_len, resolution=resolution):
                    text = render_roadmap.render(data)
                    self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
                    for line in text.splitlines():
                        if line.startswith("- X "):
                            self.assertIn("owner ask, %s" % resolution, line)

    # r13 (review-pr835-opus-r12-20261117T1621Z blocker): when the labelled base was over budget, the owner-free candidate could be LARGER than
    # master's file (it re-added '- (none parked)' in place of a shorter line, and flipped the drain line when the owner ask was the one queued
    # row), so a board master fit fell through to the over-budget collapsed tier and was written, exit 0. Class: a fallback chain whose last
    # candidate is not bounded by the file it falls back to. The r11 boundary test filtered on the board WITHOUT the owner ask, so it never saw it.
    def board_with_x(self, note_len: int, x_row: dict, merged_landing: bool = False) -> dict:
        rows = self.products()
        if merged_landing:   # q == l: the product rows were queued before the window, one landing inside it, the owner ask queued in it
            rows = [row("PRODUCT-%03d" % i, "queued", "2026-09-01T00:00:00Z") for i in range(300)]
            rows.append(row("MERGED-1", "merged", "2026-09-01T00:00:00Z", merged_utc="2026-10-22T00:00:00Z"))
        return self.data(rows + [x_row], note_len)

    def test_r13_a_board_master_fits_never_falls_through_to_an_over_budget_tier(self) -> None:
        tested = 0
        for merged_landing in (False, True):
            for note_len in range(584, 612):   # the window where master fits and the labelled base does not (597 for the repro)
                for resolution in render_roadmap.RESOLUTIONS:
                    for note in ("x", "done", "waiting"):
                        x_row = row("X", "parked", self.STAMP, origin="owner", resolution=resolution, notes=note)
                        data = self.board_with_x(note_len, x_row, merged_landing)
                        if render_roadmap._budget_size(master_render(data)) > ROADMAP_BUDGET_BYTES:
                            continue   # over budget with the owner ask as master lists it: outside this invariant
                        tested += 1
                        with self.subTest(merged_landing=merged_landing, note_len=note_len, resolution=resolution, note=note):
                            text = render_roadmap.render(data)
                            self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
                            for line in text.splitlines():
                                if line.startswith("- X "):
                                    self.assertIn("owner ask, %s" % resolution, line)
        self.assertGreater(tested, 100)

    def test_r13_the_owner_free_tier_keeps_master_s_counts_and_never_exceeds_master_s_file(self) -> None:
        # the verdict's repro: 300 queued product rows, a 597-char scope note, a resolved product owner park with a one-character note
        x_row = row("X", "parked", self.STAMP, origin="owner", resolution="done", notes="x")
        data = self.board_with_x(597, x_row)
        self.assertLessEqual(render_roadmap._budget_size(master_render(data)), ROADMAP_BUDGET_BYTES)
        text = render_roadmap.render(data)
        self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
        self.assertTrue(text.startswith(MASTER_HEADER), "this board is rendered by the base's algorithm")
        self.assertNotIn("- X ", text, "the resolved owner park has no room: it is left out, never shown without its resolution")
        self.assertNotIn("(none parked)", text, "no placeholder larger than the line it replaces")
        self.assertIn("| total | 0 | 301 |", text, "the closed owner ask stays in the counts, as master counts it")

    def test_pass2_a1_a_base_that_can_be_rendered_over_budget_is_still_product_alone(self) -> None:
        # the documented exception stays: product rows are never dropped, so a board over budget on them alone is rendered, not refused
        data = self.data(self.products(), 4000)
        self.assertGreater(render_roadmap._budget_size(master_render(data)), ROADMAP_BUDGET_BYTES)
        self.assertEqual(len(table_cards(render_roadmap.render(data))), 300)


class R4BudgetTests(unittest.TestCase):
    """OWNER-ASK-PARK-GUARD-1 r4 pass 1 A1 (review-adversary-OWNER-ASK-PARK-GUARD-1-r4-7304a0c2). test_roadmap_queue_parity.py holds
    docs/roadmap.md to 20000 bytes by st_size, so a Windows checkout (core.autocrlf=true) counts every line break as two bytes. The
    render budget is measured on that larger CRLF form, so the file is within budget in either checkout format."""

    def crlf_size(self, text: str) -> int:
        return len(text.replace("\n", "\r\n").encode("utf-8"))

    def adversary_board(self) -> dict:
        rows = [row("OWNER-%03d" % i, "parked", "2026-10-20T00:00:00Z", kind="hub-tooling", origin="owner", notes="n" * 100)
                for i in range(112)]
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-10-23T00:00:00Z", "rows": rows,
                "scope_notes": [{"title": "S", "text": "x" * 8000}]}

    def test_a1_the_adversary_board_fits_the_budget_in_a_crlf_checkout(self) -> None:
        text = render_roadmap.render(self.adversary_board())
        self.assertLessEqual(self.crlf_size(text), ROADMAP_BUDGET_BYTES)
        self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)

    # pass 2 A1 (review-adversary-OWNER-ASK-PARK-GUARD-1-r4-9e9184f9): the owner section's heading and placeholder cost bytes the base never
    # spent, so a product-only board that fit at base (19999 CRLF bytes) rendered at 20143. The last tier drops that section.
    def window_board(self, note_len: int, *extra: dict) -> dict:
        rows = [row("PRODUCT-%03d" % i, "queued", "2026-10-20T00:00:00Z") for i in range(300)]
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-10-23T00:00:00Z", "rows": rows + list(extra),
                "scope_notes": [{"title": "S", "text": "x" * note_len}]}

    def window_lengths(self) -> list[int]:
        """Note lengths whose board fits the budget with no owner section but not with one: the window the base fit and head did not."""
        found = []
        for n in range(300, 900):
            data = self.window_board(n)
            # r5: "fits at base" is measured on the embedded copy of master's renderer, not on the renderer under test
            if (render_roadmap._budget_size(render_roadmap._render(data, 0, collapsed=True)) > ROADMAP_BUDGET_BYTES
                    and render_roadmap._budget_size(master_render(data)) <= ROADMAP_BUDGET_BYTES):
                found.append(n)
        return found

    def test_a1_p2_a_board_that_fit_without_the_owner_section_still_fits(self) -> None:
        window = self.window_lengths()
        self.assertTrue(window, "the window the base fit and head did not must exist for this test to mean anything")
        owner = row("OWNER-1", "parked", "2026-10-20T00:00:00Z", kind="hub-tooling", origin="owner", notes="waiting")
        for n in (window[0], window[len(window) // 2], window[-1]):
            for extra in ((), (owner,)):
                with self.subTest(note_len=n, owners=len(extra)):
                    text = render_roadmap.render(self.window_board(n, *extra))
                    self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
                    self.assertEqual(sum(1 for c in table_cards(text) if c.startswith("PRODUCT-")), 300)   # product rows never drop
                    if not extra:   # with an owner ask the one collapsed line can fit where the empty placeholder did not: then it stays
                        self.assertNotIn("Parked owner asks", text)

    def test_a1_p2_the_owner_section_is_back_whenever_it_fits(self) -> None:
        text = render_roadmap.render(self.window_board(100))
        self.assertIn("## Parked owner asks", text.splitlines())
        self.assertIn("(no owner ask is parked)", text)

    def test_a3_check_on_an_output_that_is_not_utf8_is_a_comparison_status(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        q = Path(tmp.name) / "q.json"
        q.write_text(json.dumps({"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-10-23T00:00:00Z", "rows": []}), encoding="utf-8")
        out = Path(tmp.name) / "roadmap.md"
        out.write_bytes(b"\xff")
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(render_roadmap.main(["--card-queue", str(q), "--out", str(out), "--check"]), 1)

    def test_a1_the_budget_measure_is_the_crlf_size(self) -> None:
        for text in ("a\nb\n", "no break", "ae\xe9\n\n"):
            with self.subTest(text=text):
                self.assertEqual(render_roadmap._budget_size(text), self.crlf_size(text))


class ParkedBudgetTests(unittest.TestCase):
    """ROADMAP-RENDER-PARKED-BUDGET-1: the live board of 2026-12-05 rendered 25122 budget bytes in the collapsed tier, its
    "Parked with reason" section alone 16849, so every tier was over the 20000-byte budget and the over-budget text was written.
    The parked section now shrinks, note length first and then line count, until the file fits; an open row is never touched."""

    def board(self, open_n: int, parked_n: int, card_pad: int = 0, note: str = "n" * 200) -> dict:
        rows = [row("PRODUCT-%03d" % i, "queued", "2026-09-01T00:00:00Z") for i in range(open_n)]
        rows += [row("PARKED-%s%03d" % ("P" * card_pad, i), "parked", "2026-09-01T00:00:00Z", notes=note) for i in range(parked_n)]
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-10-23T00:00:00Z", "rows": rows}

    def parked_lines(self, text: str) -> list[str]:
        return [l for l in after_heading(text, "## Parked with reason").splitlines() if l.startswith("- ")]

    def assert_fits_with_every_open_row(self, data: dict, text: str) -> None:
        self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
        want = sorted(r["card"] for r in data["rows"] if r["state"] not in render_roadmap.CLOSED_STATES)
        self.assertEqual(table_cards(text), want)
        self.assertIn("## Parked with reason", text.splitlines())

    def test_a_parked_section_alone_over_budget_is_shrunk_by_note_length_and_every_parked_card_stays(self) -> None:
        data = self.board(60, 140)
        parked_alone = sum(len(("- %s (P3): %s\r\n" % (r["card"], "n" * 137 + "...")).encode()) for r in data["rows"] if r["state"] == "parked")
        self.assertGreater(parked_alone, ROADMAP_BUDGET_BYTES, "the fixture's parked section alone must exceed the budget")
        text = render_roadmap.render(data)
        self.assert_fits_with_every_open_row(data, text)
        lines = self.parked_lines(text)
        self.assertEqual(len(lines), 140, "note length is stepped down before any parked line is left out")
        self.assertTrue(all(":" in l for l in lines), "the notes still fit at a shorter length here")

    def test_the_note_length_is_the_longest_step_that_fits(self) -> None:
        data = self.board(60, 140)
        text = render_roadmap.render(data)
        note = self.parked_lines(text)[0].split(": ", 1)[1]
        longer = len(note) + render_roadmap.PARKED_NOTE_STEP
        self.assertLessEqual(longer, render_roadmap.NOTE_MAX, "a fitting text at full length would not be in this tier")
        over = render_roadmap._render(data, 0, collapsed=True, parked_note_max=longer)
        self.assertGreater(render_roadmap._budget_size(over), ROADMAP_BUDGET_BYTES)

    def test_when_even_note_free_parked_lines_overflow_the_list_is_capped_with_a_count_line(self) -> None:
        data = self.board(60, 400, card_pad=60)
        text = render_roadmap.render(data)
        self.assert_fits_with_every_open_row(data, text)
        lines = self.parked_lines(text)
        listed = [l for l in lines if l.startswith("- PARKED-")]
        self.assertTrue(listed, "as many parked cards as fit are still listed")
        self.assertTrue(all(":" not in l for l in listed), "the cap is reached only after the notes are gone")
        self.assertEqual(lines[-1], "- ... and %d more parked (card-queue.json)" % (400 - len(listed)))
        bigger = render_roadmap._render(data, 0, collapsed=True, parked_note_max=0, parked_cap=len(listed) + 1)
        self.assertGreater(render_roadmap._budget_size(bigger), ROADMAP_BUDGET_BYTES, "the cap is the largest that fits")

    def test_the_cli_writes_a_fitting_file_and_check_agrees(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        q, out = Path(tmp.name) / "q.json", Path(tmp.name) / "roadmap.md"
        q.write_text(json.dumps(self.board(60, 400, card_pad=60)), encoding="utf-8")
        self.assertEqual(render_roadmap.main(["--card-queue", str(q), "--out", str(out)]), 0)
        self.assertEqual(render_roadmap.main(["--card-queue", str(q), "--out", str(out), "--check"]), 0)
        self.assertLessEqual(len(out.read_bytes().replace(b"\n", b"\r\n")), ROADMAP_BUDGET_BYTES)

    def test_a_board_that_fits_keeps_full_parked_notes(self) -> None:
        data = self.board(10, 20)
        text = render_roadmap.render(data)
        self.assertEqual(text, render_roadmap._render(data, render_roadmap.OWNER_LIST_MAX))
        self.assertIn("n" * 137 + "...", text)

    # adversary r1 A1 (review-adversary-ROADMAP-RENDER-PARKED-BUDGET-1-r1-cf070367): the shrink ran on the collapsed layout only. With 300 open
    # rows, a 512-char scope note and 80 parked rows with 117-char card ids, the collapsed text at cap 0 was 20002 bytes, so the 41638-byte
    # full file was written although the base layout, its parked lines shrunk the same way, fits. Class: a leaner layout gets the parked shrink
    # too. (r2, pass 2 A2 / pass 5 A2) that layout is the LEAN collapsed text (the base's header, UTC days), never the textual-day base file.
    def a1_board(self, scope_len: int) -> dict:
        data = self.board(300, 0)
        data["generated_utc"] = "2026-12-05T16:54:00Z"
        for r in data["rows"]:
            r["source_ledger_stamp"] = "2026-12-04T00:00:00Z"
        data["rows"] += [row("PARKED-" + "A" * 110 + "%03d" % i, "parked", "2026-12-04T00:00:00Z", notes="n" * 140) for i in range(80)]
        data["scope_notes"] = [{"title": "S", "text": "x" * scope_len}]
        return data

    def test_r1_a1_the_parked_shrink_also_runs_on_the_lean_utc_layout(self) -> None:
        for scope_len in (511, 512, 520):
            data = self.a1_board(scope_len)
            with self.subTest(scope_len=scope_len):
                text = render_roadmap.render(data)
                self.assert_fits_with_every_open_row(data, text)
                self.assertIn("more parked (card-queue.json)", text)

    def test_r1_a1_the_cli_writes_the_fitting_file(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        q, out = Path(tmp.name) / "q.json", Path(tmp.name) / "roadmap.md"
        q.write_text(json.dumps(self.a1_board(520)), encoding="utf-8")
        self.assertEqual(render_roadmap.main(["--card-queue", str(q), "--out", str(out)]), 0)
        self.assertEqual(render_roadmap.main(["--card-queue", str(q), "--out", str(out), "--check"]), 0)
        self.assertLessEqual(render_roadmap._budget_size(out.read_bytes().decode("utf-8")), ROADMAP_BUDGET_BYTES)

    # adversary r1 A2: the cap loop rendered the whole file once per parked row (567 renders, still running at 30 s, on 4096 parked rows):
    # a live caller with a 30 s deadline never wrote the file. Class: the shrink search is logarithmic in the parked rows, not linear.
    def test_r1_a2_the_shrink_search_renders_a_logarithmic_number_of_times(self) -> None:
        rows = [row("PARKED-" + "A" * 80 + "%04d" % i, "parked", "2026-12-04T00:00:00Z", notes="waiting on a dependency " * 10)
                for i in range(4096)]
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T16:54:00Z", "rows": rows}
        calls = {"n": 0}
        real_render, real_base = render_roadmap._render, render_roadmap._render_base

        def counted(real):
            def wrapper(*a, **k):
                calls["n"] += 1
                return real(*a, **k)
            return wrapper
        render_roadmap._render, render_roadmap._render_base = counted(real_render), counted(real_base)
        try:
            text = render_roadmap.render(data)
        finally:
            render_roadmap._render, render_roadmap._render_base = real_render, real_base
        self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
        self.assertLessEqual(calls["n"], 8, "one owner cap, the collapsed text, the three base candidates, two shrink heads and the chosen text (8 observed)")
        listed = [l for l in self.parked_lines(text) if l.startswith("- PARKED-")]
        bigger = render_roadmap._render(data, 0, collapsed=True, parked_note_max=0, parked_cap=len(listed) + 1)
        self.assertGreater(render_roadmap._budget_size(bigger), ROADMAP_BUDGET_BYTES, "the binary search still finds the largest cap that fits")

    def test_r1_a4_a_note_limit_below_the_no_note_marker_is_no_note(self) -> None:
        for limit in (1, 2, 3, 8):
            for notes in ("abcd", ""):
                with self.subTest(limit=limit, notes=notes):
                    self.assertEqual(render_roadmap._note_tail({"notes": notes}, limit), "")
        self.assertEqual(render_roadmap._note_tail({"notes": "abcdefghijkl"}, 10), ": abcdefg...")
        self.assertEqual(render_roadmap._note_tail({"notes": ""}, 9), ": (no note)")

    def test_r1_a5_a_negative_parked_cap_is_refused(self) -> None:
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05", "rows": []}
        with self.assertRaises(ValueError):
            render_roadmap._render(data, 0, collapsed=True, parked_note_max=0, parked_cap=-1)
        with self.assertRaises(ValueError):
            render_roadmap._render(data, 0, collapsed=True, lean=True, parked_note_max=0, parked_cap=-1)

    # adversary r1 pass 2 (review-adversary-ROADMAP-RENDER-PARKED-BUDGET-1-r1-feb2b7df)
    def p2_board(self, scope_len: int, parked: list) -> dict:
        rows = [row("PRODUCT-%03d" % i, "queued", "2026-12-04T00:00:00Z") for i in range(300)] + parked
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T16:54:00Z", "rows": rows,
                "scope_notes": [{"title": "S", "text": "x" * scope_len}]}

    def test_r1_p2_a1_an_uncapped_note_free_layout_that_fits_is_taken_although_cap_zero_does_not(self) -> None:
        # one parked row "A": its note-free line is shorter than the count line, so cap 0 is larger than the uncapped text
        for scope_len in range(590, 611):
            data = self.p2_board(scope_len, [row("A", "parked", "2026-12-04T00:00:00Z", notes="n" * 140)])
            fit = [lay for lay in (render_roadmap._render(data, 0, collapsed=True, parked_note_max=0),
                                   render_roadmap._render(data, 0, collapsed=True, lean=True, parked_note_max=0)) if render_roadmap._fits(lay)]
            with self.subTest(scope_len=scope_len):
                text = render_roadmap.render(data)
                if fit:
                    self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
                    self.assertIn("- A (P3)", text)

    def test_r1_p2_a2_the_shrunk_base_layout_counts_landings_on_their_utc_day(self) -> None:
        parked = [row("PARKED-" + "A" * 110 + "%03d" % i, "parked", "2026-12-04T00:00:00Z", notes="n" * 140) for i in range(80)]
        merged = [row("MERGED-%d" % i, "merged", "2026-11-20T00:00:00Z", merged_utc="2026-11-28T23:59:59-01:00") for i in range(4)]
        data = self.p2_board(520, parked + merged)
        text = render_roadmap.render(data)
        self.assert_fits_with_every_open_row(data, text)
        self.assertIn("| 2026-11-29 | 4 | 0 |", text)
        self.assertIn("4 landed", render_roadmap.drain_line(data))

    def test_r1_p2_a3_an_owed_owner_ask_is_never_listed_as_an_ordinary_parked_row(self) -> None:
        parked = [row("PARKED-" + "A" * 110 + "%03d" % i, "parked", "2026-12-04T00:00:00Z", notes="n" * 140) for i in range(80)]
        owner = row("PARKED-OWNER", "parked", "2026-12-04T00:00:00Z", priority=1, origin="owner", notes="still owed")
        text = render_roadmap.render(self.p2_board(520, parked + [owner]))
        self.assertNotIn("- PARKED-OWNER (P1)\n", text)
        # (r2, pass 3 A5 / pass 4 A6) unconditional: this board fits in the lean layout, so a skipped fit is a failure, not a pass
        self.assertTrue(render_roadmap._fits(text))
        self.assertTrue(owner_reference(text))

    def test_r1_p2_a4_the_cap_search_is_bounded_by_parked_rows_not_all_rows(self) -> None:
        merged = [row("MERGED-%05d" % i, "merged", "2026-11-20T00:00:00Z", merged_utc="2026-11-21T00:00:00Z") for i in range(2000)]
        data = self.p2_board(497, [row("A" * 120, "parked", "2026-12-04T00:00:00Z", notes="n" * 140)] + merged)
        caps = []
        real = render_roadmap._render

        def spy(*a, **k):
            if k.get("parked_cap") is not None:
                caps.append(k["parked_cap"])
            return real(*a, **k)
        render_roadmap._render = spy
        try:
            text = render_roadmap.render(data)
        finally:
            render_roadmap._render = real
        self.assertTrue(all(c <= 1 for c in caps), caps)
        self.assertLessEqual(len(caps), 3, caps)   # (r2) one head per layout and the one chosen text
        # (r2 pass 4 A6) the shrink must have run and fit: the full collapsed text is over budget on this board
        self.assertFalse(render_roadmap._fits(real(data, 0, collapsed=True)))
        self.assertTrue(render_roadmap._fits(text))
        self.assertIn("- " + "A" * 120 + " (P3)", text)

    def test_a_board_over_budget_on_open_rows_alone_keeps_every_open_row(self) -> None:
        data = self.board(400, 50)
        data["scope_notes"] = [{"title": "S", "text": "x" * 4000}]
        text = render_roadmap.render(data)
        self.assertEqual(len(table_cards(text)), 400, "open rows are never dropped, even when the file cannot fit")


class ParkedBudgetR2Tests(unittest.TestCase):
    """ROADMAP-RENDER-PARKED-BUDGET-1 r2: the open findings of review-adversary-ROADMAP-RENDER-PARKED-BUDGET-1-r1-8f05183a (pass 3) and
    -r1-ff3fa6b0 (pass 4), each fed its exact input."""

    p2_board = ParkedBudgetTests.p2_board
    parked_lines = ParkedBudgetTests.parked_lines
    assert_fits_with_every_open_row = ParkedBudgetTests.assert_fits_with_every_open_row

    PARKED_110 = staticmethod(lambda: [row("PARKED-" + "A" * 110 + "%03d" % i, "parked", "2026-12-04T00:00:00Z", notes="n" * 140)
                                       for i in range(80)])

    def assert_cli_writes_a_fitting_file(self, data: dict) -> str:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        q, out = Path(tmp.name) / "q.json", Path(tmp.name) / "roadmap.md"
        q.write_text(json.dumps(data), encoding="utf-8")
        self.assertEqual(render_roadmap.main(["--card-queue", str(q), "--out", str(out)]), 0)
        self.assertEqual(render_roadmap.main(["--card-queue", str(q), "--out", str(out), "--check"]), 0)
        text = out.read_bytes().decode("utf-8")
        self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
        return text

    # pass 3 A1: an owed owner ask removed the lean layout, so 41651 bytes were written although the lean layout with the owner heading and
    # queue reference fits at 19925. Class: every board with an owner row gets the lean layout, with the one owner reference line.
    def test_r2_p3_a1_an_owed_owner_ask_board_gets_the_lean_layout_with_the_owner_reference(self) -> None:
        owner = row("PARKED-OWNER", "parked", "2026-12-04T00:00:00Z", priority=1, origin="owner", notes="still owed")
        data = self.p2_board(520, self.PARKED_110() + [owner])
        text = self.assert_cli_writes_a_fitting_file(data)
        self.assert_fits_with_every_open_row(data, text)
        self.assertTrue(owner_reference(text), "the owner queue reference is kept")
        self.assertNotIn("- PARKED-OWNER (P1)", text, "an owed owner ask is never an ordinary parked line")
        self.assertIn("x" * 520, after_heading(text, "## Open product and playback cards").split("| P |")[0], "scope note kept above the table")

    # pass 4 A2: the same gate fired on a closed factory owner row (any(origin == owner)).
    def test_r2_p4_a2_a_closed_owner_row_of_another_kind_does_not_remove_the_lean_layout(self) -> None:
        old = row("OWNER-OLD", "merged", "2026-12-04T00:00:00Z", kind="factory", origin="owner")
        data = self.p2_board(520, self.PARKED_110() + [old])
        text = self.assert_cli_writes_a_fitting_file(data)
        self.assert_fits_with_every_open_row(data, text)
        self.assertTrue(owner_reference(text))
        self.assertIn("product+playback open: 300\n", text)

    # pass 5 A1 (review-adversary-ROADMAP-RENDER-PARKED-BUDGET-1-r2-e02e993b): the lean layout's owner block (51 bytes) appeared for a closed
    # factory owner row the collapsed counts leave out, so the product-only board (19992) became 20001. Class: in every shrink layout an owner
    # row adds zero bytes; the lean layout points at card-queue.json through a header no larger than the base's.
    def p5_a1_board(self, with_owner: bool) -> dict:
        data = self.p2_board(575, [row("A", "parked", "2026-12-04T00:00:00Z", notes="n" * 140)])
        if with_owner:
            data["rows"].append(row("OWNER-OLD", "merged", "2026-12-04T00:00:00Z", kind="factory", origin="owner"))
        return data

    def test_r2_p5_a1_an_owner_row_alone_never_pushes_the_shrunk_file_over_budget(self) -> None:
        control = render_roadmap.render(self.p5_a1_board(False))
        self.assertLessEqual(render_roadmap._budget_size(control), ROADMAP_BUDGET_BYTES)
        data = self.p5_a1_board(True)
        text = self.assert_cli_writes_a_fitting_file(data)
        # zero added bytes: the owner board keeps at least the parked content of the product-only board (here a longer note, as its header
        # is 15 bytes shorter), and still fits
        self.assertGreaterEqual(len(self.parked_lines(text)[0]), len(self.parked_lines(control)[0]))
        self.assertTrue(owner_reference(text))
        self.assertEqual(len(table_cards(text)), 300)

    def test_r2_p5_a1_the_lean_owner_header_is_no_larger_than_the_base_header(self) -> None:
        self.assertLessEqual(render_roadmap._budget_size(render_roadmap.HEADER_LEAN_OWNER), render_roadmap._budget_size(render_roadmap.HEADER_BASE))
        self.assertNotEqual(render_roadmap.HEADER_LEAN_OWNER, render_roadmap.HEADER_BASE, "the replaced sentences must exist in HEADER_BASE")
        self.assertIn("`card-queue.json` holds them", render_roadmap.HEADER_LEAN_OWNER)

    # pass 5 A2 (DISTINGUISH, see the PR body): the only fitting candidate for this input is the textual-day base, which counts no landing for a
    # merge at 2026-12-05T23:30Z inside the window (the same pass's advisory A3, and pass 2 A2, which made every shrunk layout read UTC days).
    # The shrink tier keeps UTC days: the written file counts that landing, even though it is 9 bytes over the budget.
    def test_r2_p5_a2_the_shrink_tier_never_trades_a_utc_landing_for_bytes(self) -> None:
        rows = [row("PRODUCT-%03d" % i, "queued", "2026-11-20T00:00:00Z") for i in range(300)]
        rows.append(row("A", "parked", "2026-11-20T00:00:00Z", notes="n" * 140))
        rows.append(row("MERGED", "merged", "2026-11-20T00:00:00Z", merged_utc="2026-12-06T00:30:00+01:00"))
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T16:54:00Z", "rows": rows,
                "scope_notes": [{"title": "S", "text": "x" * 600}]}
        text = render_roadmap.render(data)
        self.assertIn("| 2026-12-05 | 1 | 0 |", text)
        self.assertIn("1 landed", render_roadmap.drain_line(data))
        self.assertIn("\n- A (P3)", text)

    # pass 4 A1 (blocker): with no base rendering the board was refused (exit 2) before; the collapsed shrink wrote it instead. Class: the
    # refusal comes before any shrink, so the shrink tier exists only where the base renders.
    def test_r2_p4_a1_a_board_with_no_base_rendering_is_still_refused_before_any_shrink(self) -> None:
        rows = [row("PARKED-%03d" % i, "parked", "0001-01-01T00:00:00Z", notes="n" * 140) for i in range(160)]
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "0001-01-06T23:30:00-01:00", "rows": rows}
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        q, out = Path(tmp.name) / "q.json", Path(tmp.name) / "roadmap.md"
        q.write_text(json.dumps(data), encoding="utf-8")
        for extra in ([], ["--check"]):
            err = io.StringIO()
            with self.subTest(extra=extra), contextlib.redirect_stderr(err):
                with self.assertRaises(SystemExit) as caught:
                    render_roadmap.main(["--card-queue", str(q), "--out", str(out), *extra])
                self.assertEqual(caught.exception.code, 2)
                self.assertFalse(out.exists())

    # pass 3 A2: one parked row "A". No parked form fits (the note-free line and the count line both overflow by a few bytes), and the
    # full-note collapsed text (20288 bytes) was written. Class: when nothing fits, the smallest candidate is written, never a larger one.
    def test_r2_p3_a2_when_no_parked_form_fits_the_smallest_candidate_is_written(self) -> None:
        data = self.p2_board(601, [row("A", "parked", "2026-09-01T00:00:00Z", notes="n" * 140)])
        text = render_roadmap.render(data)
        note_free = render_roadmap._render(data, 0, collapsed=True, parked_note_max=0)
        self.assertLessEqual(render_roadmap._budget_size(text), render_roadmap._budget_size(note_free))
        self.assertIn("\n- A (P3)\n", text, "the parked card is still listed by id")
        self.assertEqual(len(table_cards(text)), 300)

    # pass 4 A3: the lean layout fits at NOTE_MAX (19999) but the ladder started at NOTE_MAX - step, so the collapsed text at 130 was taken
    # and the fitting ' WAIT FOR PR' suffix was cut. Class: every layout is probed from NOTE_MAX, and the layout keeping most is chosen.
    def test_r2_p4_a3_the_ladder_starts_at_note_max_for_every_layout(self) -> None:
        rows = [row("PRODUCT-%03d" % i, "queued", "2026-11-20T00:00:00Z") for i in range(300)]
        rows.append(row("A", "parked", "2026-11-20T00:00:00Z", notes="n" * 127 + " WAIT FOR PR"))
        rows.append(row("MERGED-0", "merged", "2026-11-20T00:00:00Z", merged_utc="2026-12-05T23:59:59-01:00"))
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T16:54:00Z", "rows": rows,
                "scope_notes": [{"title": "S", "text": "x" * 531}]}
        text = render_roadmap.render(data)
        self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
        self.assertIn("- A (P3): " + "n" * 127 + " WAIT FOR PR\n", text)

    # pass 3 A3 / pass 4 A4: each shrink probe re-rendered the whole board (sort, recount), so 16500-22000 parked rows missed the drift
    # wrapper's 12 s deadline. Class: render() reads and sorts the board a constant number of times; parked lines are sized arithmetically.
    def test_r2_p3_a3_render_sorts_the_board_a_constant_number_of_times(self) -> None:
        n = 3000
        rows = [row("PARKED-" + "A" * 80 + "%05d" % i, "parked", "2026-12-04T00:00:00Z", notes="waiting on a dependency " * 10)
                for i in range(n)]
        rows += [row("OPEN-%05d" % i, "queued", "2026-12-04T00:00:00Z") for i in range(60)]
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T16:54:00Z", "rows": rows}
        calls = {"n": 0}
        real = render_roadmap._canonical

        def counted(r):
            calls["n"] += 1
            return real(r)
        render_roadmap._canonical = counted
        try:
            text = render_roadmap.render(data)
        finally:
            render_roadmap._canonical = real
        self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
        self.assertLessEqual(calls["n"], 8 * len(rows), "a constant number of whole-board sorts, not one per tier or probe")
        listed = [l for l in self.parked_lines(text) if l.startswith("- PARKED-")]
        bigger = render_roadmap._render(data, 0, collapsed=True, parked_note_max=0, parked_cap=len(listed) + 1)
        self.assertGreater(render_roadmap._budget_size(bigger), ROADMAP_BUDGET_BYTES, "still the largest cap that fits")

    # pass 6 A1 (review-adversary-ROADMAP-RENDER-PARKED-BUDGET-1-r2-34d526a5): the owed-owner-ask sort still ran once per owner cap (26 times):
    # 22000 owed owner asks took 14.8 s, past the drift wrapper's 12 s. Class: every whole-list sort in render() runs once per row set.
    def test_r2_p6_a1_the_owner_ask_order_is_sorted_once_per_row_set(self) -> None:
        rows = [row("OWNER-%05d" % i, "parked", "2026-12-04T00:00:00Z", origin="owner", notes="Waiting on owner confirmation. " * 64)
                for i in range(2000)]
        rows += [row("PARKED-%03d" % i, "parked", "2026-12-04T00:00:00Z", notes="Ordinary parking. " * 10) for i in range(160)]
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T16:54:00Z", "rows": rows}
        calls = {"n": 0}
        real = render_roadmap._canonical

        def counted(r):
            calls["n"] += 1
            return real(r)
        render_roadmap._canonical = counted
        try:
            text = render_roadmap.render(data)
        finally:
            render_roadmap._canonical = real
        self.assertLessEqual(calls["n"], 8 * len(rows), "a constant number of whole-list sorts, not one per owner cap")
        self.assertEqual(text, render_roadmap.render(data), "deterministic")

    # pass 6 A2 (advisory, in scope): the lean owner header said owner asks are not listed while an open product-kind owner ask is in the table.
    def test_r2_p6_a2_the_lean_owner_header_does_not_deny_listing_open_product_owner_asks(self) -> None:
        self.assertIn("other than open", render_roadmap.HEADER_LEAN_OWNER)
        self.assertNotIn("Owner asks are not listed", render_roadmap.HEADER_LEAN_OWNER)

    # pass 4 A5 (advisory, in scope): a fractional or NaN cap, a bool, or a fractional note limit is refused, never silently rounded.
    def test_r2_p4_a5_a_non_integer_parked_cap_or_note_limit_is_refused(self) -> None:
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05", "rows": [row("A", "parked", "2026-12-04", notes="n" * 11)]}
        for kwargs in ({"parked_cap": 0.5}, {"parked_cap": 1.5}, {"parked_cap": float("nan")}, {"parked_cap": True},
                       {"parked_note_max": 10.5}, {"parked_note_max": -1}, {"parked_note_max": True}):
            with self.subTest(**{k: repr(v) for k, v in kwargs.items()}):
                with self.assertRaises(ValueError):
                    render_roadmap._render(data, 0, collapsed=True, **kwargs)


class ParkedBudgetR3Tests(unittest.TestCase):
    """ROADMAP-RENDER-PARKED-BUDGET-1 r3: adversary pass 7 (review-adversary-ROADMAP-RENDER-PARKED-BUDGET-1-r2-d9c398e2).
    (r6) The note normalisations are counted at `_normalise_note`, on plain str notes: only an exact str is memoised, so a counting str
    subclass (the r3 way) is read directly every time, by design."""

    def setUp(self) -> None:
        self.counts = {"splits": 0}
        real = render_roadmap._normalise_note

        def counted(raw):
            self.counts["splits"] += 1
            return real(raw)
        patcher = mock.patch.object(render_roadmap, "_normalise_note", counted)
        patcher.start()
        self.addCleanup(patcher.stop)

    def counting_board(self, n: int, owner_n: int = 0) -> dict:
        self.counts["splits"] = 0
        rows = [row("PARK-%05d" % i, "parked", "2026-12-04T00:00:00Z", notes="Ordinary parking %d. " % i * 20)
                for i in range(n)]
        rows += [row("OWN-%05d" % i, "parked", "2026-12-04T00:00:00Z", kind="factory", origin="owner",
                     notes="Owner parking %d. " % i * 20) for i in range(owner_n)]
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T16:54:00Z", "rows": rows}

    # pass 7 A1: 22000 parked rows with 'Ordinary parking. '*300 notes took 20.4-20.8 s, past the drift wrapper's 12 s: every one of ~30
    # renders and every ladder probe re-normalised each raw 5400-char note (" ".join(split())), 33 times per row. Class: a note is
    # normalised once per render(), whatever the number of owner caps, layouts and ladder probes.
    def test_r3_p7_a1_each_parked_note_is_normalised_once_per_render(self) -> None:
        for owner_n in (0, 30):
            with self.subTest(owner_n=owner_n):
                data = self.counting_board(3000, owner_n)
                text = render_roadmap.render(data)
                self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
                self.assertLessEqual(self.counts["splits"], len(data["rows"]), "one normalisation per note, not one per render or probe")
                self.assertGreater(self.counts["splits"], 0, "the counter sees the render")
                self.counts["splits"] = 0
                self.assertEqual(text, render_roadmap.render(data), "the per-render note memo leaves the output unchanged")

    # pass 7 A1 sibling (lines 508/509, "the legacy three base renders also repeat their sorts"): every sort keyed each row on its canonical
    # JSON again, 5 serialisations of each 5400-char row. Class: a row is serialised once per render() however many sorts read it.
    def test_r3_p7_a1_each_row_is_serialised_once_per_render(self) -> None:
        data = self.counting_board(3000, 30)
        calls = {"n": 0}
        real = render_roadmap.json

        class CountingJson:
            @staticmethod
            def dumps(*args, **kwargs):
                calls["n"] += 1
                return real.dumps(*args, **kwargs)
        render_roadmap.json = CountingJson
        try:
            text = render_roadmap.render(data)
        finally:
            render_roadmap.json = real
        self.assertLessEqual(calls["n"], len(data["rows"]), "one canonical serialisation per row, not one per sort")
        self.assertEqual(text, render_roadmap.render(data))

    # pass 7 A1 class sweep (line 614, the open table): each owner cap re-read every open row's stamp as an exact instant, so 22000 open rows
    # and 30 owed owner asks (26 caps) took 6.6 s. Class: a stamp is read a constant number of times per render(), not once per cap.
    def test_r3_p7_a1_open_row_stamps_are_read_a_constant_number_of_times(self) -> None:
        rows = [row("OPEN-%04d" % i, "queued", "2026-%02d-%02dT%02d:00:00Z" % (i % 12 + 1, i % 28 + 1, i % 24)) for i in range(600)]
        rows += [row("OWN-%02d" % i, "parked", "2026-12-04T00:00:00Z", kind="factory", origin="owner", notes="n" * 100) for i in range(30)]
        rows += [row("PARKED-%04d" % i, "parked", "2026-12-04T00:00:00Z", notes="p" * 140) for i in range(400)]
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T16:54:00Z", "rows": rows}
        calls = {"n": 0}
        real = render_roadmap._instant

        def counted(stamp):
            calls["n"] += 1
            return real(stamp)
        render_roadmap._instant = counted
        try:
            text = render_roadmap.render(data)
        finally:
            render_roadmap._instant = real
        self.assertLessEqual(calls["n"], 8 * len(rows), "a constant number of stamp reads per row, not one per owner cap")
        self.assertEqual(text, render_roadmap.render(data))

    # pass 7 A1 sibling (line 360): with no owner list longer than a cap, that cap renders the same text as OWNER_LIST_MAX, so the 25 caps
    # above the longest owner list are never rendered (30 whole-board renders on an owner-free board, now 5).
    def test_r3_p7_a1_owner_caps_that_cannot_change_the_text_are_not_rendered(self) -> None:
        data = self.counting_board(3000)
        calls = {"n": 0}
        real = render_roadmap._render

        def counted(*args, **kwargs):
            calls["n"] += 1
            return real(*args, **kwargs)
        render_roadmap._render = counted
        try:
            text = render_roadmap.render(data)
        finally:
            render_roadmap._render = real
        self.assertLessEqual(calls["n"], 5, "one owner cap, the collapsed text, two shrink heads and the chosen text")
        self.assertEqual(text, render_roadmap.render(data))

    # pass 7 A1 sibling: the skipped caps are exact, not a heuristic. For a board whose longest owner list is m, every cap from m up to
    # OWNER_LIST_MAX renders the same text, so starting the loop at min(OWNER_LIST_MAX, m) returns what the full loop returned.
    def test_r3_p7_a1_caps_at_or_above_the_longest_owner_list_render_the_same_text(self) -> None:
        rows = [row("OPEN-%02d" % i, "queued", "2026-12-04T00:00:00Z") for i in range(5)]
        rows += [row("OA-%02d" % i, "queued", "2026-12-04T00:00:00Z", kind="factory", origin="owner") for i in range(3)]
        rows += [row("OP-%02d" % i, "parked", "2026-12-0%dT00:00:00Z" % (i + 1), kind="factory", origin="owner", notes="w") for i in range(4)]
        rows += [row("OC-%02d" % i, "parked", "2026-12-04T00:00:00Z", origin="owner", resolution="done") for i in range(2)]
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T16:54:00Z", "rows": rows}
        longest = render_roadmap._render(data, 4)
        for cap in range(4, render_roadmap.OWNER_LIST_MAX + 1):
            with self.subTest(cap=cap):
                self.assertEqual(render_roadmap._render(data, cap), longest)
        self.assertNotEqual(render_roadmap._render(data, 3), longest, "below the longest owner list the text changes")
        self.assertEqual(render_roadmap.render(data), render_roadmap._render(data, render_roadmap.OWNER_LIST_MAX))

    # pass 8 A1 (review-adversary-ROADMAP-RENDER-PARKED-BUDGET-1-r3-fb161a16): with no ordinary parked row the shrink tier was skipped, so the
    # collapsed text (20146 CRLF bytes) was written although the lean layout fits at 19999. Class: every tier that has a fitting layout
    # writes it; with nothing parked, the lean layout is still a candidate (and when neither fits, the smaller is written).
    def test_r3_p8_a1_with_nothing_parked_the_fitting_lean_layout_is_written(self) -> None:
        rows = [row("PRODUCT-%03d" % i, "queued", "2026-11-20T00:00:00Z") for i in range(300)]
        rows.append(row("MERGED", "merged", "2026-11-20T00:00:00Z", merged_utc="2026-12-05T23:59:59-01:00"))
        rows.append(row("OWNER-RESOLVED", "parked", "2026-11-20T00:00:00Z", origin="owner", resolution="done", notes="closed owner park"))
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T16:54:00Z", "rows": rows,
                "scope_notes": [{"title": "S", "text": "x" * 601}]}
        text = render_roadmap.render(data)
        self.assertLessEqual(render_roadmap._budget_size(text), ROADMAP_BUDGET_BYTES)
        self.assertEqual(text, render_roadmap._render(data, 0, collapsed=True, lean=True))
        self.assertEqual(len(table_cards(text)), 300, "open rows are never cut")
        self.assertTrue(owner_reference(text), "the owner queue reference survives")
        self.assertIn("| 2026-12-05 | 0 | 0 |\n| total | 0 | 0 |\n", text, "UTC days: the -01:00 merge lands on 2026-12-06, after the window")

    # pass 8 A3 (minor, introduced): a second render() (another thread, or a nested call) cleared the memos of one still running, so the
    # running one re-serialised its rows. Class: only the outermost render() clears the memos.
    def test_r3_p8_a3_a_nested_render_leaves_the_outer_memos_in_place(self) -> None:
        data = self.counting_board(600)
        inner = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05", "rows": [row("B", "queued", "2026-12-04")]}
        expected = render_roadmap.render(data)
        calls, nested = {"n": 0}, {"done": False}
        real_stats, real_json = render_roadmap._render_stats, render_roadmap.json

        def stats(*args, **kwargs):
            out = real_stats(*args, **kwargs)
            if not nested["done"]:   # another render() runs and returns while the outer one is between its row sets
                nested["done"] = True
                render_roadmap.render(inner)
            return out

        class CountingJson:
            @staticmethod
            def dumps(*args, **kwargs):
                calls["n"] += 1
                return real_json.dumps(*args, **kwargs)
        render_roadmap._render_stats, render_roadmap.json = stats, CountingJson
        try:
            text = render_roadmap.render(data)
        finally:
            render_roadmap._render_stats, render_roadmap.json = real_stats, real_json
        self.assertTrue(nested["done"])
        self.assertLessEqual(calls["n"], len(data["rows"]) + len(inner["rows"]), "the outer render's rows are serialised once")
        self.assertEqual(text, expected)
        self.assertIsNone(render_roadmap._MEMO.get(), "the outermost render() closes its scope")

    # pass 7 A8 (minor, introduced): owner_reference() matched '`card-queue.json` holds them' anywhere, including an ordinary park note,
    # so it read an owner-free file as pointing owner asks at card-queue.json. Class: the oracle reads only the header and the owner section.
    def test_r3_p7_a8_owner_reference_ignores_a_park_note_that_quotes_the_pointer(self) -> None:
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05",
                "rows": [row("A", "parked", "2026-12-04", notes="`card-queue.json` holds them"),
                         row("B", "parked", "2026-12-04", notes="- (see card-queue.json)")]}
        text = render_roadmap.render(data)
        self.assertIn("`card-queue.json` holds them", text)
        self.assertFalse(owner_reference(text))
        lean_owner = render_roadmap.HEADER_LEAN_OWNER + "generated_from: x\n"
        self.assertTrue(owner_reference(lean_owner))
        # pass 8 A4 (minor, introduced): the scoped oracle missed a real collapsed pointer in a CRLF checkout of the same file.
        collapsed = "# h\ngenerated_from: x\n\n## Parked owner asks\n\n%s\n\n## Parked with reason\n" % render_roadmap.OWNER_COLLAPSED_LINE
        for text in (lean_owner, collapsed):
            with self.subTest(text=text[:20]):
                self.assertTrue(owner_reference(text))
                self.assertTrue(owner_reference(text.replace("\n", "\r\n")))

    # sol r5 hardening: a document with no `generated_from:` line has no header, so a park note's quote is no reference.
    def test_r6_owner_reference_requires_the_header_delimiter(self) -> None:
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05",
                "rows": [row("A", "parked", "2026-12-04", notes="`card-queue.json` holds them")]}
        text = render_roadmap.render(data)
        self.assertFalse(owner_reference(text))
        for variant in (text.replace("generated_from:", "generated-from:"), text.replace("\n", "\r\n").replace("generated_from:", "x:")):
            with self.subTest(crlf="\r\n" in variant), self.assertRaises(AssertionError):
                owner_reference(variant)


class MemoScopeTests(unittest.TestCase):
    """ROADMAP-RENDER-PARKED-BUDGET-1 r5: the memo scope is local to its caller (see MemoIsolationTests for the cross-call behaviour).
    Class: process-global mutable state. These pin the scope's own lifecycle through the public entries only."""

    def test_r5_every_public_entry_leaves_no_scope_open_whether_it_returns_or_raises(self) -> None:
        self.assertIsNone(render_roadmap._MEMO.get())
        render_roadmap.render(load_fixture())
        self.assertIsNone(render_roadmap._MEMO.get())
        render_roadmap.drain_line(load_fixture())
        self.assertIsNone(render_roadmap._MEMO.get())
        with self.assertRaises(KeyError):
            render_roadmap.render({"rows": []})
        self.assertIsNone(render_roadmap._MEMO.get(), "a render that raises still closes its scope")
        with self.assertRaises(KeyError):
            render_roadmap.drain_line({"rows": []})
        self.assertIsNone(render_roadmap._MEMO.get())

    def test_r5_the_cli_load_and_render_leave_no_scope_open(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        q = Path(tmp.name) / "q.json"
        q.write_text(json.dumps(load_fixture()), encoding="utf-8")
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(render_roadmap.main(["--card-queue", str(q), "--drain-line"]), 0)
        self.assertIsNone(render_roadmap._MEMO.get())
        with mock.patch.object(Path, "read_text", side_effect=PermissionError("locked queue")), \
                contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            render_roadmap.main(["--card-queue", str(q), "--drain-line"])
        self.assertIsNone(render_roadmap._MEMO.get(), "an unreadable queue still closes the load scope")

    # pass 8 A3 (minor, introduced) kept: a nested render() never empties what the outer one is still using.
    def test_r5_a_nested_scope_restores_the_outer_scope_on_exit(self) -> None:
        def outer_body():
            outer = render_roadmap._MEMO.get()
            render_roadmap._note_text("outer  note")

            def inner_body():
                self.assertIsNot(render_roadmap._MEMO.get(), outer, "the inner scope has a memo of its own")
                render_roadmap._note_text("inner  note")
            render_roadmap._in_memo_scope(inner_body)
            self.assertIs(render_roadmap._MEMO.get(), outer)
            self.assertEqual(outer.notes, {"outer  note": "outer note"}, "the inner scope never wrote to the outer memo")
        render_roadmap._in_memo_scope(outer_body)
        self.assertIsNone(render_roadmap._MEMO.get())

    def test_r5_threads_see_no_scope_of_another_thread(self) -> None:
        seen, inside, release = [], threading.Event(), threading.Event()

        def held():
            inside.set()
            release.wait(10)

        t = threading.Thread(target=lambda: render_roadmap._in_memo_scope(held))
        t.start()
        self.assertTrue(inside.wait(10))
        try:
            seen.append(render_roadmap._MEMO.get())
            render_roadmap._in_memo_scope(lambda: self.assertEqual(render_roadmap._MEMO.get().rows, {}))
        finally:
            release.set()
            t.join(10)
        self.assertEqual(seen, [None])

    def test_r8_a_heading_line_ends_at_LF_or_CRLF_or_the_end_of_the_text_only(self) -> None:
        """(sol r7 A5) `\\r?$` consumed a lone CR before the end of the text, so 'x\\n## H\\r' read as the heading line."""
        for bad in ("x\n## H\r", "x\n## H\rbody", "x\n## H\vbody", "x\n## H\x85", "x\n## H "):
            with self.subTest(text=bad), self.assertRaises(AssertionError):
                _heading_span(bad, "## H")
        for good in ("x\n## H", "x\n## H\n", "x\n## H\r\nbody", "## H\nbody"):
            with self.subTest(text=good):
                self.assertIsNotNone(_heading_span(good, "## H"))

    # sol r3 hardening (pass 8 A5): a section heading is a whole line, so a note that quotes one mid-line is not the section.
    def test_r4_heading_readers_match_whole_lines_only(self) -> None:
        data = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05",
                "rows": [row("A", "parked", "2026-12-04", notes="n")],
                "scope_notes": [{"title": "S", "text": "quote ## Parked with reason"}]}
        text = render_roadmap.render(data)
        self.assertIn("**S.** quote ## Parked with reason", text, "the renderer accepts the note")
        for variant in (text, text.replace("\n", "\r\n")):
            with self.subTest(crlf="\r\n" in variant):
                lines = [l for l in after_heading(variant, "## Parked with reason").splitlines() if l.startswith("- ")]
                self.assertEqual(lines, ["- A (P3): n"])
                self.assertEqual(table_cards(variant), [])
        self.assertEqual(after_heading("x ## H\nbody\n## H\ntail", "## H"), "\ntail")
        self.assertEqual(after_heading("no heading here", "## H", required=False), "")
        with self.assertRaises(AssertionError):   # (r5, sol r4 hardening) a missing section is never an empty one
            after_heading("no heading here", "## H")
        with self.assertRaises(AssertionError):
            between_headings("p\n## A\nmid\n", "## A", "## B")
        self.assertEqual(before_heading("a\n## H\nb", "## H"), "a\n")
        self.assertEqual(between_headings("p\n## A\nmid\n## B\nq", "## A", "## B"), "\nmid\n")


class ParkedBudgetR5Tests(unittest.TestCase):
    """ROADMAP-RENDER-PARKED-BUDGET-1 r5: sol r4 hardening. The work counts below are exact function-call counts (no clock): a growth claim
    is pinned as a ratio at n, 2n and 4n across every input class, never as one ceiling at one size."""

    NOTE = "Waiting on a decision. " * 6   # 138 characters: one parked line is about 170 bytes

    @classmethod
    def class_board(cls, kind: str, n: int) -> dict:
        stamp = "2026-12-04T00:00:00Z"
        rows = []
        if kind == "parked":
            rows = [row("PARKED-%05d" % i, "parked", stamp, notes=cls.NOTE) for i in range(n)]
        elif kind == "mixed":
            rows = [row("OPEN-%05d" % i, "queued", stamp) for i in range(n // 4)]
            rows += [row("PARKED-%05d" % i, "parked", stamp, notes=cls.NOTE) for i in range(n)]
            rows += [row("MERGED-%05d" % i, "merged", stamp, merged_utc="2026-12-03T00:00:00Z") for i in range(n // 2)]
        elif kind == "owner":
            rows = [row("OWNER-%05d" % i, "parked", stamp, kind="factory", origin="owner", notes=cls.NOTE) for i in range(n)]
            rows += [row("PARKED-%05d" % i, "parked", stamp, notes=cls.NOTE) for i in range(n // 2)]
        elif kind == "open":
            rows = [row("OPEN-%05d" % i, "queued", stamp) for i in range(n)]
        elif kind == "merged":
            rows = [row("MERGED-%05d" % i, "merged", stamp, merged_utc="2026-12-03T00:00:00Z") for i in range(n)]
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T16:54:00Z", "rows": rows}

    @staticmethod
    def work(data: dict) -> dict:
        """Calls made by one render(): parked-line formats, whole-board renders, canonical serialisations and stamp reads."""
        names = ("_parked_line", "_render", "_canonical", "_instant")
        counts, real = dict.fromkeys(names, 0), {name: getattr(render_roadmap, name) for name in names}

        def counted(name):
            def wrapper(*args, **kwargs):
                counts[name] += 1
                return real[name](*args, **kwargs)
            return wrapper
        for name in names:
            setattr(render_roadmap, name, counted(name))
        try:
            render_roadmap.render(data)
        finally:
            for name in names:
                setattr(render_roadmap, name, real[name])
        return counts

    def test_r5_work_grows_linearly_in_every_input_class(self) -> None:
        for kind in ("parked", "mixed", "owner", "open", "merged"):
            counts = [self.work(self.class_board(kind, n)) for n in (800, 1600, 3200)]
            for name in counts[0]:
                with self.subTest(kind=kind, call=name, counts=[c[name] for c in counts]):
                    for small, big in zip(counts, counts[1:]):   # n -> 2n: at most about double, never the square
                        self.assertLessEqual(big[name], 2.2 * small[name] + 8)
            for small, big in zip(counts, counts[1:]):
                self.assertEqual(big["_render"], small["_render"], "%s: the number of whole-board renders does not depend on n" % kind)
            self.assertLessEqual(counts[-1]["_render"], render_roadmap.OWNER_LIST_MAX + 5, "%s: one render per owner cap plus a constant" % kind)

    @staticmethod
    def traced_work(data: dict) -> dict:
        """(r6, sol r5 hardening) The work `work` cannot see: every source line the renderer executes during one render(), and every element of
        the board's row list it reads (the list is instrumented, so a full copy or scan of it per row shows as n*n reads). No clock."""
        script = str(SCRIPT)
        counts = {"lines": 0, "row_reads": 0, "derived_reads": 0}

        def counting_list(key):
            class CountingRows(list):
                def __iter__(self):
                    for item in list.__iter__(self):
                        counts[key] += 1
                        yield item

                def __reversed__(self):
                    for item in list.__reversed__(self):
                        counts[key] += 1
                        yield item

                def __getitem__(self, index):
                    got = list.__getitem__(self, index)
                    counts[key] += len(got) if isinstance(index, slice) else 1
                    return got

                def copy(self):
                    counts[key] += len(self)
                    return list.copy(self)

                # (r8, sol r7 A4) the C-level whole-list reads that bypass __iter__ and __getitem__: `L + []`, `[] + L`, `L * 1`, `x in L`, `L.index`, `L.count`
                def __add__(self, other):
                    counts[key] += len(self)
                    return list.__add__(self, other)

                def __radd__(self, other):
                    counts[key] += len(self)
                    return list(other) + list.copy(self)

                def __mul__(self, times):
                    counts[key] += len(self)
                    return list.__mul__(self, times)

                __rmul__ = __mul__

                def __contains__(self, item):
                    counts[key] += len(self)
                    return list.__contains__(self, item)

                def index(self, *args):
                    counts[key] += len(self)
                    return list.index(self, *args)

                def count(self, item):
                    counts[key] += len(self)
                    return list.count(self, item)
            return CountingRows

        InputRows, DerivedRows = counting_list("row_reads"), counting_list("derived_reads")
        real_stats = render_roadmap._render_stats

        def counting_stats(*args, **kwargs):
            """(r7, sol r6 hardening) The lists the renderer derives from the board (open, parked and owed-owner rows) are read through the same
            counter: a copy or scan of one of them per row shows as n*n derived reads, as one of the input list does as n*n row reads."""
            return tuple(DerivedRows(part) if isinstance(part, list) else part for part in real_stats(*args, **kwargs))

        def local(frame, event, arg):
            if event == "line":
                counts["lines"] += 1
            return local

        def tracer(frame, event, arg):
            return local if frame.f_code.co_filename == script else None

        data = dict(data, rows=InputRows(data["rows"]))
        old = sys.gettrace()
        with mock.patch.object(render_roadmap, "_render_stats", counting_stats):
            sys.settrace(tracer)
            try:
                render_roadmap.render(data)
            finally:
                sys.settrace(old)
        return counts

    def test_r6_uncounted_work_grows_linearly_in_every_input_class(self) -> None:
        for kind in ("parked", "mixed", "owner", "open", "merged"):
            counts = [self.traced_work(self.class_board(kind, n)) for n in (400, 800, 1600)]
            for name in counts[0]:
                with self.subTest(kind=kind, measure=name, counts=[c[name] for c in counts]):
                    self.assertGreater(counts[0][name], 0, "the measure sees the render")
                    for small, big in zip(counts, counts[1:]):   # n -> 2n: at most about double, never the square
                        self.assertLessEqual(big[name], 2.2 * small[name] + 50)

    def test_r6_the_work_measure_sees_a_row_list_copied_once_per_row(self) -> None:
        """The measure is only worth keeping if it goes red on the mutation sol r5 named: one full row-list copy per row inside render."""
        real_stats = render_roadmap._render_stats

        def copying(data, collapsed=False):
            for _ in data["rows"]:
                list(data["rows"])
            return real_stats(data, collapsed)
        counts = []
        with mock.patch.object(render_roadmap, "_render_stats", copying):
            for n in (400, 800):
                counts.append(self.traced_work(self.class_board("open", n)))
        self.assertGreater(counts[1]["row_reads"], 3.5 * counts[0]["row_reads"], "doubling the rows quadruples the reads of a per-row copy")

    def test_r7_the_work_measure_sees_a_derived_list_copied_once_per_row(self) -> None:
        """(sol r6 hardening) The same mutation as above, on each list the renderer derives (open rows, parked rows, owed owner asks) instead of
        the input list: `for _ in L: list(L)` inside _render. It passed all three scaling tests; the derived reads now quadruple when n doubles."""
        real_render = render_roadmap._render
        for kind, index in (("open", 0), ("parked", 1), ("owner", 5)):
            def copying(data, cap, *args, _index=index, **kwargs):
                part = kwargs["stats"][_index]
                for _ in part:
                    list(part)
                return real_render(data, cap, *args, **kwargs)
            counts = []
            with mock.patch.object(render_roadmap, "_render", copying):
                for n in (400, 800):
                    counts.append(self.traced_work(self.class_board(kind, n)))
            with self.subTest(kind=kind, derived_reads=[c["derived_reads"] for c in counts]):
                self.assertGreater(counts[1]["derived_reads"], 3.5 * counts[0]["derived_reads"], "doubling the rows quadruples the reads of a per-row copy")

    def test_r8_the_work_measure_sees_every_form_of_whole_list_read_once_per_row(self) -> None:
        """(sol r7 A4) The mutation above in other spellings. `for _ in L: L + []` read the whole list through C code that the wrapper did not
        count, and passed the scaling tests while copying 160,000, 640,000 and 2,560,000 references. Each form must now go red."""
        real_render = render_roadmap._render
        forms = {"concatenate": lambda part: part + [], "prepend": lambda part: [] + part, "repeat": lambda part: part * 1,
                 "contains": lambda part: object() in part, "index": lambda part: part.index(part[0]) if len(part) > 1 else 0,
                 "count": lambda part: part.count(None), "slice": lambda part: part[:], "copy": lambda part: part.copy(),
                 "unpack": lambda part: [*part], "sorted": lambda part: sorted(part, key=id)}
        for name, form in forms.items():
            def copying(data, cap, *args, _form=form, **kwargs):
                part = kwargs["stats"][0]
                for _ in part:
                    _form(part)
                return real_render(data, cap, *args, **kwargs)
            counts = []
            with mock.patch.object(render_roadmap, "_render", copying):
                for n in (400, 800):
                    counts.append(self.traced_work(self.class_board("open", n)))
            with self.subTest(form=name, derived_reads=[c["derived_reads"] for c in counts]):
                self.assertGreater(counts[1]["derived_reads"], 3.5 * counts[0]["derived_reads"], "doubling the rows quadruples the reads")

    def test_r5_the_parked_boards_really_reach_the_shrink_tier(self) -> None:
        for kind in ("parked", "mixed", "owner"):
            data = self.class_board(kind, 800)
            with self.subTest(kind=kind):
                self.assertGreater(self.work(data)["_parked_line"], 800, "the ladder formats every parked line: the shrink tier ran")
                self.assertTrue(render_roadmap._fits(render_roadmap.render(data)))

    # sol r4 hardening: `if fit:` skipped every assertion when no scope length in the sweep had a fitting layout.
    def test_r5_the_boundary_sweep_exercises_both_the_fitting_and_the_non_fitting_branch(self) -> None:
        fitting, over = 0, 0
        for scope_len in range(590, 611):
            data = ParkedBudgetTests.p2_board(ParkedBudgetTests(), scope_len, [row("A", "parked", "2026-12-04T00:00:00Z", notes="n" * 140)])
            layouts = [render_roadmap._render(data, 0, collapsed=True, lean=lean, parked_note_max=0) for lean in (False, True)]
            text = render_roadmap.render(data)
            if any(render_roadmap._fits(lay) for lay in layouts):
                fitting += 1
                self.assertTrue(render_roadmap._fits(text), scope_len)
                self.assertIn("- A (P3)", text)
            else:
                over += 1
        self.assertGreater(fitting, 0, "some scope length in 590..610 has a fitting note-free layout")
        self.assertGreater(over, 0, "and some does not, so both branches of the sweep ran")

    # sol r4 hardening: the fallback when no form fits had no direct output assertion.
    def test_r5_when_no_layout_fits_the_smallest_candidate_is_written_with_every_open_row(self) -> None:
        data = ParkedBudgetTests.p2_board(ParkedBudgetTests(), 4000, [row("PARKED-%02d" % i, "parked", "2026-12-04T00:00:00Z", notes="n" * 140)
                                                                  for i in range(40)])
        candidates = [render_roadmap._render(data, 0, collapsed=True, lean=lean, parked_note_max=0, parked_cap=cap)
                      for lean in (False, True) for cap in (None, 0)]
        self.assertFalse(any(render_roadmap._fits(c) for c in candidates), "no layout fits this board")
        expected = min(candidates, key=render_roadmap._budget_size)   # min keeps the first of equals: the shrink tier's own tie order
        text = render_roadmap.render(data)
        self.assertEqual(text, expected)
        self.assertEqual(len(table_cards(text)), 300, "open rows are never cut")
        self.assertIn("(card-queue.json)", text, "parked cards are never silently omitted: the reference stays")


class _Row(dict):
    """A row that can be weakly referenced: a memo that keeps the board alive after render() returns shows as a live reference."""


class _Text(str):
    """A string that can be weakly referenced (a note or stamp used as a memo key)."""


class MemoIsolationTests(unittest.TestCase):
    """ROADMAP-RENDER-PARKED-BUDGET-1 r5 (sol r4 blocker): the memos belong to one render, never to the process. Class: process-global mutable
    state (a depth count and the memos it guards) shared by independent calls: a stale read after another call's scope kept the memos alive,
    and every completed board was retained while any scope stayed open. Every test here states the behaviour (render equals a clean render,
    and nothing of a returned render stays reachable) and never an internal name, so it runs on the old and the new code alike."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    @contextlib.contextmanager
    def independent_cli_read_held(self):
        """An independent main(--drain-line) on another thread, parked inside its queue read: its memo scope is open until the release."""
        queue = Path(self.tmp.name) / "anchor.json"
        queue.write_text(json.dumps(load_fixture()), encoding="utf-8")
        inside, release = threading.Event(), threading.Event()
        holder, real_read = {}, Path.read_text

        def read_text(path, *args, **kwargs):
            if threading.current_thread() is holder.get("thread") and path == queue:
                inside.set()
                release.wait(30)
            return real_read(path, *args, **kwargs)

        holder["thread"] = threading.Thread(target=lambda: render_roadmap.main(["--card-queue", str(queue), "--drain-line"]))
        with mock.patch.object(Path, "read_text", read_text), contextlib.redirect_stdout(io.StringIO()):
            holder["thread"].start()
            try:
                self.assertTrue(inside.wait(10), "the independent read is parked inside its scope")
                yield
            finally:
                release.set()
                holder["thread"].join(30)

    @staticmethod
    def tied_board(first_note: str) -> dict:
        """Two parked rows tied on card, priority and stamp: only the canonical JSON (so the notes) orders them."""
        stamp = "2026-12-04T00:00:00Z"
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T00:00:00Z",
                "rows": [row("A", "parked", stamp, notes=first_note), row("A", "parked", stamp, notes="b")]}

    @staticmethod
    def parked_lines(text: str) -> list:
        return [l for l in after_heading(text, "## Parked with reason").splitlines() if l.startswith("- ")]

    def test_r5_a_render_after_a_completed_one_reads_the_rows_as_they_are_now(self) -> None:
        data = self.tied_board("a")
        with self.independent_cli_read_held():
            self.assertEqual(self.parked_lines(render_roadmap.render(data)), ["- A (P3): a", "- A (P3): b"])
            data["rows"][0]["notes"] = "z"   # the same row objects, edited between two renders
            second = render_roadmap.render(data)
        self.assertEqual(self.parked_lines(second), ["- A (P3): b", "- A (P3): z"], "r3 and a fresh render order b before z")
        self.assertEqual(second, render_roadmap.render(copy.deepcopy(data)))

    def test_r5_a_scope_opened_inside_another_reads_its_own_rows(self) -> None:
        data = self.tied_board("a")
        def body():
            self.assertEqual(self.parked_lines(render_roadmap.render(data)), ["- A (P3): a", "- A (P3): b"])
            data["rows"][0]["notes"] = "z"
            self.assertEqual(self.parked_lines(render_roadmap.render(data)), ["- A (P3): b", "- A (P3): z"])
        render_roadmap._in_memo_scope(body)

    def test_r5_boards_that_completed_while_another_scope_is_open_are_not_retained(self) -> None:
        refs = []
        with self.independent_cli_read_held():
            for i in range(300):
                note, stamp = _Text("note %d" % i), _Text("2026-12-04T%02d:00:00Z" % (i % 24))
                r = _Row(row("CARD-%d" % i, "parked", stamp, notes=note))
                refs += [weakref.ref(r), weakref.ref(note), weakref.ref(stamp)]
                render_roadmap.render({"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T00:00:00Z", "rows": [r]})
                del r, note, stamp
            gc.collect()
            alive = sum(1 for ref in refs if ref() is not None)
        self.assertEqual(alive, 0, "%d of %d references to completed boards are still held by a memo" % (alive, len(refs)))

    def test_r5_a_returned_render_and_a_returned_drain_line_hold_nothing(self) -> None:
        note, stamp = _Text("a note"), _Text("2026-12-04T00:00:00Z")
        r = _Row(row("CARD-1", "parked", stamp, notes=note))
        board = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T00:00:00Z", "rows": [r]}
        render_roadmap.render(board)
        render_roadmap.drain_line(board)
        refs = [weakref.ref(r), weakref.ref(note), weakref.ref(stamp)]
        del r, note, stamp, board
        gc.collect()
        self.assertEqual([ref() for ref in refs], [None, None, None])

    def test_r5_threads_rendering_together_each_get_a_clean_render_and_keep_nothing(self) -> None:
        data = load_fixture()
        expected = render_roadmap.render(data)
        results, failures, refs = [], [], []

        def work(n):
            try:
                for i in range(15):
                    note = _Text("n %d %d" % (n, i))
                    board = copy.deepcopy(data)
                    board["rows"].append(_Row(row("T-%d-%d" % (n, i), "parked", "2026-10-20T00:00:00Z", notes=note)))
                    refs.append(weakref.ref(note))
                    results.append((render_roadmap.render(board), board["rows"][-1]["card"]))
                    del board, note
            except Exception as exc:   # pragma: no cover - reported below
                failures.append(exc)

        old_interval = sys.getswitchinterval()
        sys.setswitchinterval(1e-6)
        try:
            threads = [threading.Thread(target=work, args=(n,)) for n in range(6)]
            for t in threads:
                t.start()
            for t in threads:
                t.join(120)
        finally:
            sys.setswitchinterval(old_interval)
        self.assertEqual(failures, [])
        self.assertEqual(len(results), 90)
        for text, card in results:
            self.assertIn("- %s (P3): n " % card, text)
            self.assertEqual(table_cards(text), table_cards(expected), "the open table is the clean render's")
        gc.collect()
        self.assertEqual(sum(1 for ref in refs if ref() is not None), 0)


class _SplitsToSecond(str):
    """Equal to "same" by value, yet split() yields ["second"]: the renderer must read the string it was given, not an equal one it saw earlier."""

    def split(self, *args, **kwargs):
        return ["second"]


class _Unhashable(str):
    __hash__ = None


class _SchedulingNote(str):
    """A note whose split() hands the running render's context to an event-loop callback, the way any callback scheduled mid-render does."""
    loop = None
    handles: list = []

    def split(self, *args, **kwargs):
        type(self).handles.append(type(self).loop.call_soon(lambda: None))
        return str.split(self, *args, **kwargs)


class MemoValueSemanticsTests(unittest.TestCase):
    """ROADMAP-RENDER-PARKED-BUDGET-1 r6 (sol r5 blockers). Class: a memo whose answer can differ from the uncached call.
    1. The note and UTC-day memos were keyed by the string's value, so an equal-valued string with its own split() read the first one's text,
       and a string that cannot be hashed raised where the uncached call renders it. Only an exact `str` is memoised now.
    2. A callback scheduled during a render copies the render's context; the context kept the scope's memo, and so every row of the board,
       after the scope had ended. A closed scope's memo is empty and stays empty (a callback running later in that context fills nothing)."""

    STAMP = "2026-12-04T00:00:00Z"

    def board(self, note_a="same", note_b="same", stamp=None, generated=None, merged=None) -> dict:
        stamp = stamp or self.STAMP
        rows = [row("A", "parked", stamp, notes=note_a), row("B", "parked", stamp, notes=note_b),
                row("OPEN-1", "queued", stamp), row("MERGED-1", "merged", stamp, merged_utc=merged or "2026-12-03T00:00:00Z")]
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": generated or "2026-12-05T00:00:00Z", "rows": rows}

    def test_r6_an_equal_valued_string_with_its_own_split_renders_its_own_note(self) -> None:
        text = render_roadmap.render(self.board("same", _SplitsToSecond("same")))
        self.assertIn("- A (P3): same\n", text)
        self.assertIn("- B (P3): second\n", text, "B's own split() decides B's note, as the uncached call reads it")
        self.assertEqual(text, render_roadmap.render(self.board("same", "second")))
        flipped = render_roadmap.render(self.board(_SplitsToSecond("same"), "same"))   # the other order: the subclass is seen first
        self.assertIn("- A (P3): second\n", flipped)
        self.assertIn("- B (P3): same\n", flipped)

    def test_r6_a_string_that_cannot_be_hashed_renders_as_its_value_would(self) -> None:
        plain = render_roadmap.render(self.board("wait", "wait"))
        self.assertEqual(render_roadmap.render(self.board(_Unhashable("wait"), _Unhashable("wait"))), plain, "notes")
        self.assertEqual(render_roadmap.render(self.board("wait", "wait", stamp=_Unhashable(self.STAMP))), plain, "source stamp")
        self.assertEqual(render_roadmap.render(self.board("wait", "wait", generated=_Unhashable("2026-12-05T00:00:00Z"))), plain, "generated stamp")
        self.assertEqual(render_roadmap.render(self.board("wait", "wait", merged=_Unhashable("2026-12-03T00:00:00Z"))), plain, "merged stamp")

    def test_r6_drain_line_reads_a_string_that_cannot_be_hashed(self) -> None:
        expected = render_roadmap.drain_line(self.board("wait"))
        for name, kwargs in (("source", {"stamp": _Unhashable(self.STAMP)}), ("generated", {"generated": _Unhashable("2026-12-05T00:00:00Z")}),
                             ("merged", {"merged": _Unhashable("2026-12-03T00:00:00Z")})):
            with self.subTest(stamp=name):
                self.assertEqual(render_roadmap.drain_line(self.board("wait", **kwargs)), expected)

    def retained_after(self, entry) -> int:
        """Rows still alive after `entry(board)` returned and the callbacks it scheduled ran, while their handles (and so contexts) are kept."""
        import asyncio
        loop = asyncio.new_event_loop()
        self.addCleanup(loop.close)
        _SchedulingNote.loop, _SchedulingNote.handles = loop, []
        self.addCleanup(lambda: setattr(_SchedulingNote, "handles", []))
        rows = [_Row(row("CARD-%d" % i, "parked", self.STAMP, notes=_SchedulingNote("wait %d" % i))) for i in range(5)]
        refs = [weakref.ref(r) for r in rows]
        board = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T00:00:00Z", "rows": rows}
        entry(board)
        del rows, board
        loop.call_soon(loop.stop)
        loop.run_forever()   # the scheduled callbacks run; the handles stay in _SchedulingNote.handles
        gc.collect()
        self.assertGreater(len(_SchedulingNote.handles), 0, "the scheduling note ran")
        return sum(1 for ref in refs if ref() is not None)

    def test_r6_a_callback_scheduled_during_a_render_does_not_keep_the_board(self) -> None:
        self.assertEqual(self.retained_after(render_roadmap.render), 0)

    def test_r6_a_callback_scheduled_during_a_drain_line_does_not_keep_the_board(self) -> None:
        self.assertEqual(self.retained_after(lambda board: (render_roadmap.drain_line(board), render_roadmap.render(board))), 0)

    def test_r7_a_callback_scheduled_from_a_row_lookup_in_drain_line_does_not_keep_the_board(self) -> None:
        """(sol r6 hardening) drain_line reads no note, so the scheduling note of the tests above never runs inside it. A row lookup does: the
        callback is now scheduled from inside drain_line's own scope, and nothing else runs there afterwards."""
        import asyncio

        class SchedulingRow(_Row):
            loop = None
            handles: list = []

            def __getitem__(self, key):
                type(self).handles.append(type(self).loop.call_soon(lambda: None))
                return dict.__getitem__(self, key)

        loop = asyncio.new_event_loop()
        self.addCleanup(loop.close)
        SchedulingRow.loop, SchedulingRow.handles = loop, []
        rows = [SchedulingRow(row("CARD-%d" % i, "parked", self.STAMP, notes="wait")) for i in range(5)]
        refs = [weakref.ref(r) for r in rows]
        board = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T00:00:00Z", "rows": rows}
        render_roadmap.drain_line(board)
        del rows, board
        loop.call_soon(loop.stop)
        loop.run_forever()
        gc.collect()
        self.assertGreater(len(SchedulingRow.handles), 0, "a row lookup ran inside drain_line")
        self.assertEqual(sum(1 for ref in refs if ref() is not None), 0)

    def late_write(self, case: str) -> "tuple":
        """(r7, sol r6 blocker) A worker handed a copy of the render's context is inside a memoised call, past its `is the scope open` check, and
        blocked in the work that computes the value; the render returns (its scope closes); only then is the worker let go to store its value.
        Returns (the memo the worker held, weakref to the row it was given or None)."""
        entered, gate, worker, result = threading.Event(), threading.Event(), {}, {}
        late = _Row(row("LATE", "factory", self.STAMP, notes="late"))
        targets = {"row": ("json", "dumps", lambda: render_roadmap._canonical(late)),
                   "note": (render_roadmap, "_normalise_note", lambda: render_roadmap._note_text("late  note")),
                   "day": (render_roadmap, "_utc_day_of", lambda: render_roadmap._utc_day("2026-11-20T00:00:00Z"))}   # a stamp the board never reads
        owner, name, call = targets[case]
        owner = render_roadmap.json if owner == "json" else owner
        real = getattr(owner, name)
        test = self

        def blocking(*args, **kwargs):
            if threading.current_thread() is worker.get("thread"):
                entered.set()
                gate.wait(30)
            return real(*args, **kwargs)

        class Spawning(str):
            def split(self, *args, **kwargs):
                if "thread" not in worker:
                    ctx = contextvars.copy_context()
                    worker["ctx"] = ctx
                    worker["thread"] = threading.Thread(target=lambda: ctx.run(call))
                    worker["thread"].start()
                    test.assertTrue(entered.wait(10), "the worker is inside the memoised call")
                return str.split(self, *args, **kwargs)

        with mock.patch.object(owner, name, blocking):
            try:
                render_roadmap.render(self.board(Spawning("wait"), "wait"))
            finally:
                gate.set()
                worker["thread"].join(30)
        memo = worker["ctx"].run(render_roadmap._MEMO.get)
        ref = weakref.ref(late) if case == "row" else None
        worker.clear()
        del late, targets, call
        gc.collect()
        return memo, ref

    def test_r7_a_worker_that_passed_the_open_check_stores_nothing_after_the_scope_closed(self) -> None:
        for case, store in (("row", "rows"), ("note", "notes"), ("day", "days")):
            with self.subTest(cache=case):
                memo, ref = self.late_write(case)
                self.assertIsNotNone(memo, "the worker's context still names the render's memo")
                self.assertFalse(memo.open)
                self.assertEqual(getattr(memo, store), {}, "the closed memo took a late write")
                self.assertEqual((memo.rows, memo.notes, memo.days), ({}, {}, {}))
                if ref is not None:
                    self.assertIsNone(ref(), "the row of a completed render is collectible")

    def test_r7_a_worker_inside_the_open_scope_still_fills_it(self) -> None:
        """The other side of the race: a write that lands while the scope is open is kept (the memo is not simply disabled)."""
        def body():
            memo = render_roadmap._MEMO.get()
            worker = threading.Thread(target=lambda ctx=contextvars.copy_context(): ctx.run(render_roadmap._note_text, "a  b"))
            worker.start()
            worker.join(10)
            self.assertEqual(memo.notes, {"a  b": "a b"})
        render_roadmap._in_memo_scope(body)

    def test_r7_an_interrupt_at_any_line_of_the_scope_leaves_the_caller_clean(self) -> None:
        """(sol r6 blocker) KeyboardInterrupt injected before each executable line of the scope's entry and exit code, in render and in drain_line:
        afterwards the caller's context holds no memo, and every memo the scope made is closed and empty (so a context a callback captured keeps
        no row). One interrupt per run, as a Ctrl-C delivers one."""
        import dis
        scope = render_roadmap._in_memo_scope.__code__
        codes = [scope, render_roadmap._Memo.close.__code__, render_roadmap._release.__code__]
        targets = [(code, line) for code in codes for _off, line in dis.findlinestarts(code) if line is not None]
        self.assertGreater(len(targets), 8)
        created, installed, delivered = [], [], 0
        real_var = render_roadmap._MEMO

        class Recording(render_roadmap._Memo):
            __slots__ = ()

            def __init__(self):
                super().__init__()
                created.append(self)

        class Probe:
            """The scope's context variable, noting every memo the scope installs (one never installed is unreachable from any context)."""
            def get(self):
                return real_var.get()

            def set(self, value):
                installed.append(value)
                return real_var.set(value)

        probe = Probe()

        def attempt(entry, tracer):
            """Runs in a context of its own, so a scope that leaks a memo cannot colour the next attempt."""
            raised = False
            old = sys.gettrace()
            sys.settrace(tracer)
            try:
                entry(self.board("wait", "wait"))
            except KeyboardInterrupt:
                raised = True
            finally:
                sys.settrace(old)
            return raised, probe.get()

        for entry in (render_roadmap.render, render_roadmap.drain_line):
            for code, line in targets:
                fired = []

                def local(frame, event, arg, line=line):
                    if event == "line" and frame.f_lineno == line and not fired:
                        fired.append(True)
                        raise KeyboardInterrupt
                    return local

                def tracer(frame, event, arg, code=code, local=local):
                    return local if frame.f_code is code else None
                created.clear()
                installed.clear()
                with self.subTest(entry=entry.__name__, line=line, function=code.co_name), \
                        mock.patch.object(render_roadmap, "_Memo", Recording), mock.patch.object(render_roadmap, "_MEMO", probe):
                    raised, left_in_caller = contextvars.Context().run(attempt, entry, tracer)
                    if not fired:   # a line the interpreter never reports as a line event (a def or decorator line): nothing was injected
                        continue
                    delivered += 1
                    self.assertTrue(raised, "the interrupt reached the caller")
                    self.assertIsNone(left_in_caller, "the caller's context holds a memo")
                    for memo in created:
                        self.assertEqual((memo.rows, memo.notes, memo.days), ({}, {}, {}))
                        if any(memo is seen for seen in installed):
                            self.assertFalse(memo.open, "a context a callback captured would still fill this memo")
        self.assertGreaterEqual(delivered, 10, "the sweep delivered an interrupt at each executable line of the scope")

    def test_r8_an_interrupt_at_any_trace_event_of_any_entry_leaves_the_caller_clean(self) -> None:
        """(sol r7 A1) The line sweep above never reached the frames BETWEEN lines: the call of a function, its return, and the frames of the
        library that wraps it. An interrupt at the call of contextlib's __exit__ (or the return of its __enter__) never resumed the scope's
        generator, so its finally never ran and the memo stayed installed and open. Here one KeyboardInterrupt is raised at EVERY call, line and
        return event of every frame that belongs to the scope in render, drain_line and the CLI's load (this module's own scope code, plus any
        frame of contextlib: none may stand between the install and the release), and afterwards the caller's context holds no memo and every
        memo the scope made is closed and empty."""
        own = {render_roadmap.render.__code__, render_roadmap.drain_line.__code__, render_roadmap.main.__code__,
               render_roadmap._release.__code__, render_roadmap._Memo.close.__code__, render_roadmap._Memo.__init__.__code__}
        for name in ("_in_memo_scope", "_memo_scope"):
            if hasattr(render_roadmap, name):
                own.add(getattr(render_roadmap, name).__code__)
        created, installed, real_var = [], [], render_roadmap._MEMO

        class Recording(render_roadmap._Memo):
            __slots__ = ()

            def __init__(self):
                super().__init__()
                created.append(self)

        class Probe:
            def get(self):
                return real_var.get()

            def set(self, value):
                installed.append(value)
                return real_var.set(value)

        probe = Probe()
        entries = {"render": lambda: render_roadmap.render(self.board("wait", "wait")),
                   "drain_line": lambda: render_roadmap.drain_line(self.board("wait", "wait")),
                   "main --drain-line": lambda: render_roadmap.main(["--card-queue", str(FIXTURE), "--drain-line"])}

        def run(entry, at):
            """(events seen, interrupt delivered, interrupt reached the caller, what the caller's context holds afterwards). at=None only counts."""
            seen, fired, visited = [0], [], set()

            def hit():
                seen[0] += 1
                if seen[0] == at and not fired:
                    fired.append(True)
                    raise KeyboardInterrupt

            def local(frame, event, arg):
                if event == "line":
                    # The second visit of a line inside one call is a `with` statement's implicit __exit__ (the lock in _Memo.close): CPython
                    # delivers a signal there only after the __exit__ call has returned, which a trace hook can pre-empt (it leaked the lock
                    # and deadlocked the sweep). A real Ctrl-C cannot land there, so that point is not swept; every call, return and first visit is.
                    if (frame, frame.f_lineno) in visited:
                        return local
                    visited.add((frame, frame.f_lineno))
                if event in ("line", "return"):
                    hit()
                return local

            def tracer(frame, event, arg):
                code = frame.f_code
                if code in own or code.co_filename == contextlib.__file__:
                    hit()   # the call event
                    return local
                return None
            created.clear()
            installed.clear()
            raised = False
            old = sys.gettrace()
            with mock.patch.object(render_roadmap, "_Memo", Recording), mock.patch.object(render_roadmap, "_MEMO", probe), \
                    contextlib.redirect_stdout(io.StringIO()):
                sys.settrace(tracer)
                try:
                    entry()
                except KeyboardInterrupt:
                    raised = True
                finally:
                    sys.settrace(old)
            return seen[0], bool(fired), raised, probe.get()

        for name, entry in entries.items():
            total = contextvars.Context().run(run, entry, None)[0]
            self.assertGreater(total, 8, "%s: the sweep sees the scope's events" % name)
            for at in range(1, total + 1):
                with self.subTest(entry=name, event=at, of=total):
                    _seen, fired, raised, left = contextvars.Context().run(run, entry, at)
                    self.assertTrue(fired and raised, "the interrupt was delivered and reached the caller")
                    self.assertIsNone(left, "the caller's context holds a memo")
                    for memo in created:
                        for store in ("rows", "notes", "subnotes", "days"):
                            self.assertEqual(getattr(memo, store, {}), {}, "the scope's %s memo is emptied" % store)
                        if any(memo is seen_memo for seen_memo in installed):
                            self.assertFalse(memo.open, "a context a callback captured would still fill this memo")

    def test_r8_a_note_whose_split_answers_differently_per_call_is_read_once_per_render(self) -> None:
        """(sol r7 A2) The layout search measured one answer of a note's split() and the chosen layout was formatted from another: a text
        that overflowed the budget (20,088 CRLF bytes) was returned as the fitting one. A str subclass is still read by its own split(), but
        once per render, so what is measured is what is written."""
        class Changing(str):
            def split(self, *args, **kwargs):
                self.calls = getattr(self, "calls", 0) + 1
                return ["x"] if 6 <= self.calls <= 9 else ["x" * 140]

        def board(note) -> dict:
            return {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-05T00:00:00Z",
                    "rows": [row("PARK-A", "parked", "2026-12-05T00:00:00Z", notes=note)],
                    "scope_notes": [{"title": "S", "text": "s" * 9123}]}
        note = Changing("x")
        text = render_roadmap.render(board(note))
        self.assertTrue(render_roadmap._fits(text), "the chosen layout fits: %d bytes" % render_roadmap._budget_size(text))
        self.assertEqual(note.calls, 1, "the note's split() ran once in the render")
        self.assertEqual(text, render_roadmap.render(board("x" * 140)), "read as its own (first) answer, as a plain string of that value is")

    def test_r7_owner_reference_reads_a_line_as_LF_or_CRLF_only(self) -> None:
        """(sol r6 hardening) A pointer line glued between VT, FF or U+2028 inside one line of text is ordinary text, not the collapsed line."""
        pointer = render_roadmap.OWNER_COLLAPSED_LINE
        for sep in ("\v", "\f", "\x1c", "\x85", " "):
            text = "# Roadmap\n\ngenerated_from: x\n\n## Parked owner asks\n\nnote%s%s%send\n\n## Next\n" % (sep, pointer, sep)
            with self.subTest(sep=repr(sep)):
                self.assertFalse(owner_reference(text))
        for newline in ("\n", "\r\n"):
            self.assertTrue(owner_reference(("# Roadmap\n\ngenerated_from: x\n\n## Parked owner asks\n\n%s\n\n## Next\n" % pointer).replace("\n", newline)))

    def test_r6_a_closed_scope_stays_empty_when_its_context_is_entered_later(self) -> None:
        captured = {}

        class Capturing(str):
            def split(self, *args, **kwargs):
                captured["ctx"] = contextvars.copy_context()
                return str.split(self, *args, **kwargs)

        render_roadmap.render(self.board(Capturing("wait")))
        later = _Row(row("LATER", "parked", self.STAMP, notes="n"))
        ref = weakref.ref(later)
        captured["ctx"].run(render_roadmap._canonical, later)   # a callback that runs in the render's context after the render ended
        captured["ctx"].run(render_roadmap._note_text, "late  note")
        captured["ctx"].run(render_roadmap._utc_day, self.STAMP)
        del later
        gc.collect()
        self.assertIsNone(ref(), "the closed scope's memo took nothing from a later call")
        memo = captured["ctx"].run(render_roadmap._MEMO.get)
        self.assertTrue(memo is None or not (memo.rows or memo.notes or memo.days), "and holds nothing")

    def test_r6_a_plain_string_is_still_memoised_inside_a_scope(self) -> None:
        def body():
            render_roadmap._note_text("a  b")
            render_roadmap._note_text("a  b")
            render_roadmap._utc_day(self.STAMP)
            memo = render_roadmap._MEMO.get()
            self.assertEqual(memo.notes, {"a  b": "a b"})
            self.assertEqual(list(memo.days), [self.STAMP])
        render_roadmap._in_memo_scope(body)


if __name__ == "__main__":
    unittest.main()
