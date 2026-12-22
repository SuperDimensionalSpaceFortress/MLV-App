"""Tests for render_roadmap.py: docs/roadmap.md rendered from the board's card-queue.json.

The real card-queue.json is board-local (gitignored) and absent from hosted CI, so every
case here runs against `testdata/render_roadmap_card_queue.json` or rows built in memory.
Run: py -3 -m unittest tools.coordination.test_render_roadmap -v
"""

from __future__ import annotations

import contextlib
import copy
import errno
import hashlib
import importlib.util
import io
import json
import os
import posixpath
import random
import re
import signal
import stat
import subprocess
import sys
import tempfile
import unittest
from datetime import date
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "render_roadmap.py"
FIXTURE = HERE / "testdata" / "render_roadmap_card_queue.json"

_spec = importlib.util.spec_from_file_location("render_roadmap", SCRIPT)
render_roadmap = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(render_roadmap)


def load_fixture() -> dict:
    return json.loads(FIXTURE.read_text(encoding="utf-8"))


# (ROADMAP-RENDER-PARKED-SPLIT-1 r3 A8) the parked heading as its physical line: a scope note may hold the same words mid-line
PARKED_HEADING_LINE = "\n## Parked with reason\n"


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


def table_cards(text: str) -> list[str]:
    """Card column of the open-rows table, in rendered order."""
    out = []
    for line in text.split("## Drain")[0].splitlines():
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
        self.section = self.text.split(PARKED_HEADING_LINE)[1]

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
        section = render_roadmap.render(data).split(PARKED_HEADING_LINE)[1]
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
        open_part, rest = text.split("## Drain")
        self.assertIn(SCOPE_NOTE_LINE, open_part)
        self.assertLess(open_part.index(SCOPE_NOTE_LINE), open_part.index("| P | card |"))
        self.assertIn(SCOPE_NOTE_LINE, rest.split(PARKED_HEADING_LINE)[1])

    def test_note_text_is_data_so_the_not_deferred_clause_survives_verbatim(self) -> None:
        text = render_roadmap.render(self.with_notes(SCOPE_NOTE))
        self.assertIn("Not deferred: macOS compilation stays green (KEPT-ONE, PR #9001).", text)

    def test_several_notes_render_in_queue_order(self) -> None:
        second = {"title": "Second", "text": "Later note."}
        text = render_roadmap.render(self.with_notes(SCOPE_NOTE, second))
        part = text.split("## Drain")[0]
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
        self.assertIn("## Parked owner asks", text)
        section = text.split("## Parked owner asks")[1].split(PARKED_HEADING_LINE)[0]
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
        reason = render_roadmap.render(self.owner_board()).split(PARKED_HEADING_LINE)[1]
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
        asks = text.split("## Parked owner asks")[1].split(PARKED_HEADING_LINE)[0]
        reason = text.split(PARKED_HEADING_LINE)[1]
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
        return render_roadmap.render(data).split("## Parked owner asks")[1].split(PARKED_HEADING_LINE)[0]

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
        self.assertIn("## Parked owner asks", text)
        self.assertIn("- (no owner ask is parked)", text.split("## Parked owner asks")[1])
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
        return render_roadmap.render(data).split("## Parked owner asks")[1].split(PARKED_HEADING_LINE)[0]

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
        owed = text.split("## Parked owner asks")[1].split(PARKED_HEADING_LINE)[0]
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
                self.assertNotIn("owner ask", text.split("## Parked owner asks")[0].split("## Drain")[1])   # no (incl. ...) suffix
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
        owed = text.split("## Parked owner asks")[1].split(PARKED_HEADING_LINE)[0]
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
        self.assertIn("## Parked owner asks", text)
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


PARKED_LINE_RX = re.compile(r"^- ([A-Za-z0-9][A-Za-z0-9._-]*) \(P-?\d+[,)]", re.MULTILINE)   # (r3 A8) P-1 is a priority too


class ParkedSplitTests(unittest.TestCase):
    """ROADMAP-RENDER-PARKED-SPLIT-1: the parked backlog grows every day and every product/playback park is listed, so the single
    tracked file went over its 20000-byte budget (25487 B from the live queue on 2026-12-16). With --parked-out the "Parked with
    reason" section is its own rendered file: the main file stays within budget however many rows are parked, and every row stays
    discoverable (open rows in the main table, parked rows in the parked file); --check fails when either file drifts."""

    GENERATED = "2026-12-16T14:00:00Z"
    OLD = "2026-09-01T00:00:00Z"   # outside the 7-day window, so parked rows move no drain count

    def board(self, parked_n: int, note_len: int = 140, open_n: int = 30, owner_parked_n: int = 0, owner_open_n: int = 0) -> dict:
        rows = [row("OPEN-PRODUCT-CARD-%03d" % i, "queued", self.OLD) for i in range(open_n)]
        rows += [row("PARKED-PRODUCT-CARD-WITH-A-LONG-ID-%04d" % i, "parked", self.OLD,
                     notes=("parked because " + "x" * note_len)[:note_len]) for i in range(parked_n)]
        rows += [row("OWNER-ASK-%02d" % i, "parked", self.OLD, origin="owner", notes="owed " + "y" * 90) for i in range(owner_parked_n)]
        rows += [row("OWNER-OPEN-%02d" % i, "queued", self.OLD, kind="hub-tooling", priority=1, origin="owner")
                 for i in range(owner_open_n)]
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": self.GENERATED, "rows": rows, "scope_notes": [SCOPE_NOTE]}

    def run_main(self, data: dict, *extra: str) -> tuple:
        """main() with --out roadmap.md --parked-out roadmap-parked.md in a temp dir: (exit code, main path, parked path, stderr)."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(os.path.realpath(tmp.name))   # (r3 A4) the renderer writes through resolved paths; the write mocks compare these
        q, out, parked = root / "q.json", root / "roadmap.md", root / "roadmap-parked.md"
        q.write_text(json.dumps(data), encoding="utf-8")
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            try:
                code = render_roadmap.main(["--card-queue", str(q), "--out", str(out), "--parked-out", str(parked), *extra])
            except SystemExit as exc:   # argparse refuses an unknown flag with SystemExit(2)
                code = exc.code
        return code, out, parked, err.getvalue()

    def cli_again(self, out: Path, parked: Path, *extra: str) -> tuple:
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            code = render_roadmap.main(["--card-queue", str(out.parent / "q.json"), "--out", str(out), "--parked-out", str(parked), *extra])
        return code, err.getvalue()

    def assert_every_row_discoverable(self, data: dict, main_text: str, parked_text: str) -> None:
        open_cards = sorted(r["card"] for r in data["rows"] if r["state"] not in render_roadmap.CLOSED_STATES)
        parked_cards = sorted(r["card"] for r in data["rows"] if r["state"] == "parked" and r.get("origin") != "owner")
        self.assertEqual(sorted(table_cards(main_text)), open_cards)
        self.assertEqual(sorted(PARKED_LINE_RX.findall(parked_text.split("\n## Parked with reason\n")[1])), parked_cards)
        self.assertEqual(PARKED_LINE_RX.findall(main_text.split("\n## Parked with reason\n")[1]), [], "no parked line stays in the main file")

    def test_red_a_growing_parked_backlog_keeps_the_tracked_roadmap_within_budget(self) -> None:
        data = self.board(150)
        # the single file the renderer wrote before this card is over budget on parked product rows alone
        self.assertGreater(render_roadmap._budget_size(render_roadmap.render(data)), ROADMAP_BUDGET_BYTES)
        code, out, parked, err = self.run_main(data)
        self.assertEqual(code, 0, err)
        main_text, parked_text = out.read_bytes().decode("utf-8"), parked.read_bytes().decode("utf-8")
        self.assertLessEqual(render_roadmap._budget_size(main_text), ROADMAP_BUDGET_BYTES)
        self.assertLessEqual(render_roadmap._budget_size(parked_text), render_roadmap.PARKED_BUDGET_BYTES)
        self.assert_every_row_discoverable(data, main_text, parked_text)
        self.assertIn("Listed in [roadmap-parked.md](roadmap-parked.md)", main_text)
        self.assertIn("[roadmap.md](roadmap.md)", parked_text)
        self.assertEqual(code, 0)
        self.assertEqual(self.cli_again(out, parked, "--check")[0], 0)

    def test_the_main_file_does_not_grow_with_the_parked_backlog(self) -> None:
        """Once the parked backlog pushes the single file past its budget the tier stops changing, so the main file is constant."""
        # (r3 A9) the pointer's digest names each parked file; everything else, and the size, is constant
        mains = [re.sub(r"sha256 [0-9a-f]{64}", "sha256 <digest>", render_roadmap.render_split(self.board(n, owner_open_n=10))[0])
                 for n in (150, 1000, 3000)]
        self.assertEqual(mains[0], mains[1])
        self.assertEqual(mains[1], mains[2])
        for n in (0, 10, 60, 150, 1000):
            with self.subTest(parked_n=n):
                self.assertLessEqual(render_roadmap._budget_size(render_roadmap.render_split(self.board(n))[0]), ROADMAP_BUDGET_BYTES)

    def test_parked_notes_shrink_to_the_widest_width_that_fits_and_no_row_is_dropped(self) -> None:
        for parked_n, width in ((60, 140), (150, 100), (250, 30)):
            with self.subTest(parked_n=parked_n):
                data = self.board(parked_n)
                main_text, parked_text = render_roadmap.render_split(data)
                self.assertIn("Park notes are cut to %d characters" % width, parked_text)
                self.assertLessEqual(render_roadmap._budget_size(parked_text), render_roadmap.PARKED_BUDGET_BYTES)
                self.assert_every_row_discoverable(data, main_text, parked_text)

    def test_past_the_narrowest_width_every_row_is_kept_and_the_overrun_is_reported(self) -> None:
        data = self.board(600)
        code, out, parked, err = self.run_main(data)
        self.assertEqual(code, 0, err)
        parked_text = parked.read_bytes().decode("utf-8")
        self.assertGreater(render_roadmap._budget_size(parked_text), render_roadmap.PARKED_BUDGET_BYTES)
        self.assertIn("over its 25000-byte budget", err)
        self.assert_every_row_discoverable(data, out.read_bytes().decode("utf-8"), parked_text)

    def test_the_split_is_the_single_render_cut_in_two_when_that_fits(self) -> None:
        single = render_roadmap.render(load_fixture())
        main_text, parked_text = render_roadmap.render_split(load_fixture())
        head, section = single.split("\n## Parked with reason\n")
        self.assertTrue(main_text.startswith(head + "\n## Parked with reason\n\n"))
        self.assertTrue(parked_text.endswith("\n## Parked with reason\n" + section))
        self.assertEqual(len(GENERATED_FROM_LINE_RX.findall(parked_text)), 1)
        self.assertIn("generated_from: 2026-10-23T12:00:00Z\n", parked_text)

    def test_a1_the_main_file_is_the_single_file_above_the_parked_heading(self) -> None:
        """r2 adversary A1: the hub's drift detector renders the SINGLE file and counts its open table against the tracked main file.
        A split whose tier was chosen by the main file's size kept open owner rows the collapsed single file drops: permanent false
        drift. The split now takes render()'s tier, so everything above the parked heading is the single file's text."""
        boards = [load_fixture(), self.board(10, owner_open_n=26), self.board(150, owner_open_n=26),
                  self.board(150, owner_parked_n=render_roadmap.OWNER_LIST_MAX, owner_open_n=26), self.board(1000, owner_open_n=26)]
        for i, data in enumerate(boards):
            with self.subTest(board=i):
                single_head = render_roadmap.render(data).split("\n## Parked with reason\n")[0]
                main_head = render_roadmap.render_split(data)[0].split("\n## Parked with reason\n")[0]
                self.assertEqual(main_head, single_head)
                self.assertEqual(sorted(table_cards(main_head)), sorted(table_cards(single_head)))

    def test_check_fails_when_either_file_drifts_or_is_missing(self) -> None:
        code, out, parked, err = self.run_main(self.board(150))
        self.assertEqual(code, 0, err)
        self.assertEqual(self.cli_again(out, parked, "--check")[0], 0)
        for path in (out, parked):   # a CRLF checkout of either file is not drift
            path.write_bytes(path.read_bytes().replace(b"\n", b"\r\n"))
        self.assertEqual(self.cli_again(out, parked, "--check")[0], 0)
        good = parked.read_bytes()
        dropped = b"".join(l for l in good.splitlines(keepends=True) if b"CARD-WITH-A-LONG-ID-0007 " not in l)
        self.assertLess(len(dropped), len(good))
        parked.write_bytes(dropped)   # one parked row removed by hand
        code, err = self.cli_again(out, parked, "--check")
        self.assertEqual(code, 1)
        self.assertIn("roadmap-parked.md is stale", err)
        parked.unlink()
        code, err = self.cli_again(out, parked, "--check")
        self.assertEqual(code, 1)
        self.assertIn("is missing", err)
        self.assertFalse(parked.exists(), "--check writes nothing")
        self.assertEqual(self.cli_again(out, parked)[0], 0)
        out.write_bytes(out.read_bytes() + b"extra\n")
        self.assertEqual(self.cli_again(out, parked, "--check")[0], 1)

    def bare(self, out: Path, *extra: str) -> tuple:
        """main() with --out only (the old single-file command): (exit code, stderr)."""
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            try:
                code = render_roadmap.main(["--card-queue", str(out.parent / "q.json"), "--out", str(out), *extra])
            except SystemExit as exc:
                code = exc.code
        return code, err.getvalue()

    def test_a2_a_bare_out_on_a_split_pair_re_renders_the_pair(self) -> None:
        """r2 adversary A2: the old single-file command (no --parked-out) on docs/roadmap.md restored the inline parked section and left
        the companion stale. With roadmap-parked.md beside --out it is the parked file, so the pair stays split and in step."""
        code, out, parked, err = self.run_main(self.board(150))
        self.assertEqual(code, 0, err)
        self.assertEqual(self.bare(out, "--check")[0], 0)
        newer = self.board(151)
        newer["generated_utc"] = "2026-12-16T15:00:00Z"
        (out.parent / "q.json").write_text(json.dumps(newer), encoding="utf-8")
        self.assertEqual(self.bare(out, "--check")[0], 1)
        code, err = self.bare(out)
        self.assertEqual(code, 0, err)
        main_text, parked_text = out.read_bytes().decode("utf-8"), parked.read_bytes().decode("utf-8")
        self.assertEqual((main_text, parked_text), render_roadmap.render_split(newer))
        self.assert_every_row_discoverable(newer, main_text, parked_text)
        self.assertEqual(self.cli_again(out, parked, "--check")[0], 0)

    def test_a_single_file_check_on_a_split_roadmap_is_stale_not_silent(self) -> None:
        """With no companion beside --out, a bare --check against a split main file still reads stale."""
        code, out, parked, err = self.run_main(self.board(150))
        self.assertEqual(code, 0, err)
        parked.unlink()
        self.assertEqual(self.bare(out, "--check")[0], 1)

    def test_a5_no_output_may_be_the_queue_or_the_other_output(self) -> None:
        """r2 adversary A5: --parked-out naming the queue overwrote it with Markdown, and two hard-linked names passed the spelling
        check and wrote one file twice. Both refuse (exit 2) and change nothing; so does the pre-existing --out == --card-queue."""
        code, out, parked, err = self.run_main(self.board(10))
        self.assertEqual(code, 0, err)
        q = out.parent / "q.json"
        before = {p: p.read_bytes() for p in (q, out, parked)}
        link = out.parent / "linked.md"
        os.link(out, link)
        for argv in (["--out", str(out), "--parked-out", str(q)], ["--out", str(q)], ["--out", str(q), "--parked-out", str(parked)],
                     ["--out", str(out), "--parked-out", str(link)]):
            with self.subTest(argv=argv):
                err = io.StringIO()
                with contextlib.redirect_stderr(err), self.assertRaises(SystemExit) as raised:
                    render_roadmap.main(["--card-queue", str(q), *argv])
                self.assertEqual(raised.exception.code, 2)
                self.assertIn("must name a different file", err.getvalue())
                self.assertEqual({p: p.read_bytes() for p in before}, before)

    def test_a6_a_failed_second_write_changes_neither_file(self) -> None:
        """r2 adversary A6: main was written before parked, so a parked write that failed left the new main with the old parked file."""
        code, out, parked, err = self.run_main(self.board(150))
        self.assertEqual(code, 0, err)
        newer = self.board(152)
        newer["generated_utc"] = "2026-12-16T15:00:00Z"
        (out.parent / "q.json").write_text(json.dumps(newer), encoding="utf-8")
        before = (out.read_bytes(), parked.read_bytes())
        for failure in (PermissionError("denied (test)"), KeyboardInterrupt()):   # (pass 2 A3) an interrupt is restored too
            with self.subTest(failure=type(failure).__name__):
                with mock.patch.object(render_roadmap, "_put", self.failing_write(parked, failure)):
                    if isinstance(failure, KeyboardInterrupt):
                        with self.assertRaises(KeyboardInterrupt):
                            self.cli_again_code(out, parked)
                    else:
                        code, err = self.cli_again_code(out, parked)
                        self.assertEqual(code, 2)
                        self.assertIn("no output file was changed", err)
                self.assertEqual((out.read_bytes(), parked.read_bytes()), before)
                self.assertEqual(sorted(p.name for p in out.parent.iterdir()), ["q.json", "roadmap-parked.md", "roadmap.md"])

    @staticmethod
    def failing_write(target: Path, failure: BaseException, restore_fails: Path = None):
        """A render_roadmap._put (the one write and restore seam) that raises `failure` on the first write to `target` (and on every
        write to `restore_fails`)."""
        real, state = render_roadmap._put, {"failed": False}

        def write_bytes(self_path, data, *expect):
            if self_path == restore_fails:
                raise PermissionError("restore denied (test)")
            if self_path == target and not state["failed"]:
                state["failed"] = True
                raise failure
            return real(self_path, data, *expect)
        return write_bytes

    def test_a2_pass2_a_failed_restore_names_the_file_left_changed(self) -> None:
        """r2 pass 2 A2: when the restore of the main file fails too, the message must not say nothing changed."""
        code, out, parked, err = self.run_main(self.board(150))
        self.assertEqual(code, 0, err)
        newer = self.board(152)
        newer["generated_utc"] = "2026-12-16T15:00:00Z"
        (out.parent / "q.json").write_text(json.dumps(newer), encoding="utf-8")
        real, calls = render_roadmap._put, []

        def write_bytes(self_path, data, *expect):
            calls.append(self_path)
            if self_path == parked or (self_path == out and len(calls) > 1):   # parked fails, then the restore of main fails
                raise PermissionError("denied (test)")
            return real(self_path, data, *expect)

        with mock.patch.object(render_roadmap, "_put", write_bytes):
            code, err = self.cli_again_code(out, parked)
        self.assertEqual(code, 2)
        self.assertNotIn("no output file was changed", err)
        # (r3 A6) the parked write failed before it changed a byte, so only the main file is named
        self.assertEqual(err.split("CHANGED ", 1)[1].strip(), str(out))

    def test_a6_pass2_a_linked_output_is_replaced_not_written_through(self) -> None:
        """r2 pass 2 A6 (superseded by r4 pass 7 A1, hub route rule E): the single-file write used to update the file behind a hard
        link. A write through an existing name can reach a file that name was linked to a moment after the check (the queue), so the
        output name is now REPLACED: it holds the render, and another hard link to the old file keeps the old bytes."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        published, out = Path(tmp.name) / "published.md", Path(tmp.name) / "roadmap.md"
        published.write_bytes(b"old\n")
        os.link(published, out)
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(render_roadmap.main(["--card-queue", str(FIXTURE), "--out", str(out)]), 0)
        self.assertEqual(out.read_bytes(), render_roadmap.render(load_fixture()).encode("utf-8"))
        self.assertEqual(published.read_bytes(), b"old\n")
        self.assertEqual(sorted(p.name for p in Path(tmp.name).iterdir()), ["published.md", "roadmap.md"], "no temp file left")

    def test_a7_pass2_an_empty_output_name_is_a_typed_refusal(self) -> None:
        """r2 pass 2 A7: '--out=' is Path('.'), and with_name() raised ValueError (a traceback, exit 1)."""
        for argv in (["--out="], ["--out=", "--check"], ["--out", "x.md", "--parked-out="]):
            with self.subTest(argv=argv):
                err = io.StringIO()
                with contextlib.redirect_stderr(err), self.assertRaises(SystemExit) as raised:
                    render_roadmap.main(["--card-queue", str(FIXTURE), *argv])
                self.assertEqual(raised.exception.code, 2)
                self.assertIn("must name a file", err.getvalue())

    @staticmethod
    def edge_board(n: int, last_chain: str, with_owner: bool) -> dict:
        """n open product rows with long chains, no parks, no scope notes (r2 pass 2 A4); the last chain empty is A1's accepted board,
        and one open owner ask of another kind appended is A2's board."""
        rows = [row("CARD-%03d-%s" % (i, "A" * 95), "queued", "2026-11-01", priority=1,
                    order_chain={"chain": last_chain if i == n - 1 else "X" * 90, "index": 1}) for i in range(n)]
        if with_owner:
            rows.append({"card": "OWNER-1", "kind": "hub-tooling", "origin": "owner", "state": "queued", "priority": 1,
                         "source_ledger_stamp": "2026-11-01"})
        return {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-16T15:09:35Z", "rows": rows}

    def edge_boards(self) -> list:
        return [self.edge_board(n, c, o) for n in range(60, 90) for c in ("X" * 90, "") for o in (False, True)]

    def test_r3_a1_a2_the_main_file_is_render_s_tier_and_never_written_over_budget(self) -> None:
        """r3 A1, A2: at the budget edge the r2 fallback picked another tier, which still gave a main file over budget (A1: one empty
        chain) or dropped an open owner row the single file lists (A2: the drift detector then reads an added card). Now the main file is
        always render()'s tier above the parked heading, and a main file over budget is refused (exit 2) with nothing written. Swept over
        every edge board: both outcomes must be seen, and in each the open table equals the single file's."""
        outcomes = {0: 0, 2: 0}
        for i, data in enumerate(self.edge_boards()):
            single = render_roadmap.render(data)
            main_text, _parked = render_roadmap.render_split(data)
            with self.subTest(board=i):
                self.assertEqual(main_text.split(PARKED_HEADING_LINE)[0], single.split(PARKED_HEADING_LINE)[0])
                self.assertEqual(sorted(table_cards(main_text)), sorted(table_cards(single)))
                code, out, parked, err = self.run_main(data)
                outcomes[code] = outcomes.get(code, 0) + 1
                if render_roadmap._budget_size(main_text) <= ROADMAP_BUDGET_BYTES:
                    self.assertEqual(code, 0, err)
                    self.assertEqual(out.read_bytes().decode("utf-8"), main_text)
                else:
                    self.assertEqual(code, 2, err)
                    self.assertIn("over its 20000-byte budget", err)
                    self.assertIn("no output file was changed", err)
                    self.assertFalse(out.exists() or parked.exists())
        self.assertGreater(outcomes[0], 0)
        self.assertGreater(outcomes[2], 0, "the sweep must reach a board whose main file is over budget")
        # A1's exact board: a single file that fits, whose main file is over in every tier
        a1 = self.edge_board(74, "", False)
        self.assertLessEqual(render_roadmap._budget_size(render_roadmap.render(a1)), ROADMAP_BUDGET_BYTES)
        self.assertEqual(self.run_main(a1)[0], 2)

    def test_r3_a2_the_owner_row_the_single_file_lists_is_never_dropped_from_the_main_file(self) -> None:
        """r3 A2's exact board: 73 product rows, the last with an empty chain, plus OWNER-1 of another kind."""
        board = self.edge_board(73, "", True)
        single = render_roadmap.render(board)
        self.assertIn("OWNER-1", table_cards(single))
        self.assertIn("OWNER-1", table_cards(render_roadmap.render_split(board)[0]))

    def cli_again_code(self, out: Path, parked: Path, *extra: str) -> tuple:
        """cli_again, with a SystemExit (a _die or argparse refusal) read as its exit code: (exit code, stderr)."""
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            try:
                code = render_roadmap.main(["--card-queue", str(out.parent / "q.json"), "--out", str(out), "--parked-out", str(parked),
                                            *extra])
            except SystemExit as exc:
                code = exc.code
        return code, err.getvalue()

    def test_a7_outputs_with_no_relative_link_are_a_typed_refusal(self) -> None:
        """r2 adversary A7: os.path.relpath raises ValueError across Windows volumes; that was a traceback, not exit 2."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        out, parked = Path(tmp.name) / "roadmap.md", Path(tmp.name) / "roadmap-parked.md"
        err = io.StringIO()
        with mock.patch.object(render_roadmap, "_link", side_effect=ValueError("path is on mount 'D:', start on mount 'C:'")), \
                contextlib.redirect_stderr(err), self.assertRaises(SystemExit) as raised:
            render_roadmap.main(["--card-queue", str(FIXTURE), "--out", str(out), "--parked-out", str(parked)])
        self.assertEqual(raised.exception.code, 2)
        self.assertIn("same volume", err.getvalue())
        self.assertFalse(out.exists() or parked.exists())

    def test_a8_links_to_paths_with_spaces_and_hashes_work(self) -> None:
        """r2 adversary A8: '[../parked dir/roadmap #1.md](../parked dir/roadmap #1.md)' is not a Markdown link (space, '#')."""
        main_text, parked_text = render_roadmap.render_split(load_fixture(), "../parked dir/roadmap #1.md", "../main dir/a(b).md")
        self.assertIn("Listed in [../parked dir/roadmap #1.md](../parked%20dir/roadmap%20%231.md),", main_text)
        self.assertIn("[../main dir/a(b).md](../main%20dir/a%28b%29.md)", parked_text)
        self.assertEqual(render_roadmap._md_link("a]b[c\\.md"), "[a\\]b\\[c\\\\.md](a%5Db%5Bc%5C.md)")
        self.assertEqual(render_roadmap._md_link("roadmap-parked.md"), "[roadmap-parked.md](roadmap-parked.md)")

    def test_parked_out_must_differ_from_out(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        out = Path(tmp.name) / "roadmap.md"
        err = io.StringIO()
        with contextlib.redirect_stderr(err), self.assertRaises(SystemExit) as raised:
            render_roadmap.main(["--card-queue", str(FIXTURE), "--out", str(out), "--parked-out", str(out)])
        self.assertEqual(raised.exception.code, 2)
        # the refusal names the reason (an unknown --parked-out flag also exits 2, so the code alone proves nothing)
        self.assertIn("--parked-out must name a different file than --out", err.getvalue())
        self.assertFalse(out.exists())

    def test_the_renderer_and_the_parity_test_share_the_parked_budget(self) -> None:
        self.assertEqual(render_roadmap.PARKED_BUDGET_BYTES, _parity.PARKED_BUDGET_BYTES)

    EMPTY = {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-16T14:00:00Z", "rows": []}

    def tmp_root(self) -> Path:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(os.path.realpath(tmp.name))
        (root / "q.json").write_text(json.dumps(self.EMPTY), encoding="utf-8")
        return root

    def refused(self, root: Path, *argv: str) -> str:
        err = io.StringIO()
        with contextlib.redirect_stderr(err), self.assertRaises(SystemExit) as raised:
            render_roadmap.main(["--card-queue", str(root / "q.json"), *argv])
        self.assertEqual(raised.exception.code, 2, err.getvalue())
        return err.getvalue()

    def test_r3_a3_two_links_to_one_absent_file_are_one_output(self) -> None:
        """r3 A3: two symlinks to the same ABSENT target passed (samefile raises before the target exists); both writes hit one file."""
        root = self.tmp_root()
        try:
            os.symlink(root / "target.md", root / "roadmap.md")
            os.symlink(root / "target.md", root / "roadmap-parked.md")
        except (OSError, NotImplementedError) as exc:
            self.skipTest("no symlink here: %s" % exc)
        err = self.refused(root, "--out", str(root / "roadmap.md"), "--parked-out", str(root / "roadmap-parked.md"))
        self.assertIn("--parked-out must name a different file than --out", err)
        self.assertFalse((root / "target.md").exists())

    def test_r3_a3_identity_is_the_resolved_path_on_every_host(self) -> None:
        """r3 A3 without symlink rights: the identity is os.path.realpath's, so two spellings it resolves to one absent file are one."""
        root = self.tmp_root()
        real = os.path.realpath

        def realpath(p, *a, **k):
            return str(root / "target.md") if Path(p).name in ("a.md", "b.md") else real(p, *a, **k)
        with mock.patch.object(render_roadmap.os.path, "realpath", realpath):
            self.assertTrue(render_roadmap._same_file(render_roadmap._resolve(root / "a.md"), render_roadmap._resolve(root / "b.md")))
        self.assertFalse(render_roadmap._same_file(render_roadmap._resolve(root / "a.md"), render_roadmap._resolve(root / "b.md")))

    def test_r3_a3_a10_a_stream_or_control_character_name_is_refused(self) -> None:
        """r3 A3: roadmap.md::$DATA is roadmap.md on NTFS under a spelling no identity check reads. A control character would break the
        pointer line (A10 sibling). Both refuse (exit 2) and write nothing; a drive letter is still a drive."""
        root = self.tmp_root()
        for argv in (["--out", str(root / "roadmap.md"), "--parked-out", str(root / "roadmap.md::$DATA")],
                     ["--out", str(root / "roadmap.md:alt"), "--parked-out", str(root / "p.md")],
                     ["--out", str(root / "road\nmap.md"), "--parked-out", str(root / "p.md")],
                     ["--out", str(root / "roadmap.md"), "--parked-out", str(root / "p\x1b.md")]):
            with self.subTest(argv=argv):
                self.assertIn("must name a plain file", self.refused(root, *argv))
                self.assertEqual(sorted(p.name for p in root.iterdir()), ["q.json"])
        self.assertEqual(render_roadmap._name_problem(Path("C:/x/roadmap.md")), "")

    def test_r3_a4_a_dangling_link_output_is_restored_as_a_link(self) -> None:
        """r3 A4: a dangling symlink output was backed up as absent, and a failed parked write then unlinked the LINK and left the new
        target. Now the write acts on the resolved target: the failure removes target.md and the link is still there, still dangling."""
        root = self.tmp_root()
        out, parked = root / "roadmap.md", root / "roadmap-parked.md"
        try:
            os.symlink(root / "target.md", out)
        except (OSError, NotImplementedError) as exc:
            self.skipTest("no symlink here: %s" % exc)
        parked.write_bytes(b"old parked\n")
        with mock.patch.object(render_roadmap, "_put", self.failing_write(parked, PermissionError("denied (test)"))):
            code, err = self.cli_again_code(out, parked)
        self.assertEqual(code, 2, err)
        self.assertIn("no output file was changed", err)
        self.assertTrue(out.is_symlink())
        self.assertFalse((root / "target.md").exists())
        self.assertEqual(parked.read_bytes(), b"old parked\n")

    def interrupted(self, out: Path, parked: Path, restore_failure: BaseException) -> tuple:
        """The parked write lands in full (r7 pass 9 A3: _put replaces the entry, so all of its bytes or none; a cut-off prefix is not a
        state this run can leave) then raises KeyboardInterrupt; the parked restore raises restore_failure; the main restore succeeds.
        (raised exception, stderr); self.parked_written holds the parked bytes this run wrote."""
        real, state = render_roadmap._put, {"parked": 0}

        def write_bytes(self_path, data, *expect):
            if self_path == parked:
                state["parked"] += 1
                if state["parked"] == 1:
                    real(self_path, data, *expect)
                    self.parked_written = data
                    raise KeyboardInterrupt()
                raise restore_failure
            return real(self_path, data, *expect)
        err = io.StringIO()
        with mock.patch.object(render_roadmap, "_put", write_bytes), contextlib.redirect_stderr(err), \
                self.assertRaises(KeyboardInterrupt) as raised:
            render_roadmap.main(["--card-queue", str(out.parent / "q.json"), "--out", str(out), "--parked-out", str(parked)])
        return raised.exception, err.getvalue()

    def test_r3_a5_an_interrupt_still_reports_the_file_left_changed_and_restores_the_rest(self) -> None:
        """r3 A5: the interrupt was re-raised before the CHANGED diagnostic, and a second interrupt during the restore skipped the other
        files. Both restore failures (an OSError, a second KeyboardInterrupt) now name the parked file, restore main, then re-raise."""
        for restore_failure in (PermissionError("restore denied (test)"), KeyboardInterrupt()):
            with self.subTest(restore_failure=type(restore_failure).__name__):
                code, out, parked, err = self.run_main(self.board(10))
                self.assertEqual(code, 0, err)
                newer = self.board(12)
                (out.parent / "q.json").write_text(json.dumps(newer), encoding="utf-8")
                old_main = out.read_bytes()
                _exc, err = self.interrupted(out, parked, restore_failure)
                self.assertEqual(parked.read_bytes(), self.parked_written)
                self.assertEqual(out.read_bytes(), old_main, "main is restored after the second failure")
                self.assertEqual(err.split("CHANGED ", 1)[1].strip(), str(parked))

    def test_r3_a6_a_file_whose_open_failed_is_not_reported_changed(self) -> None:
        """r3 A6: parked was marked touched before its open, so an unchanged parked file (read-only, every write refused before it
        truncated) was reported CHANGED. Now only files whose bytes still differ, read back, are named."""
        code, out, parked, err = self.run_main(self.board(10))
        self.assertEqual(code, 0, err)
        (out.parent / "q.json").write_text(json.dumps(self.board(12)), encoding="utf-8")
        before = (out.read_bytes(), parked.read_bytes())
        real = render_roadmap._put

        def write_bytes(self_path, data, *expect):
            if self_path == parked:
                raise PermissionError("read-only (test)")
            return real(self_path, data, *expect)
        with mock.patch.object(render_roadmap, "_put", write_bytes):
            code, err = self.cli_again_code(out, parked)
        self.assertEqual(code, 2)
        self.assertIn("no output file was changed", err)
        self.assertNotIn("CHANGED", err)
        self.assertEqual((out.read_bytes(), parked.read_bytes()), before)

    def two_queues(self) -> tuple:
        """r3 A7's queues A and B (one generated_utc): A has OPEN-A queued and PARK-A parked, B has OPEN-B queued and PARK-A parked."""
        def q(open_card, park_card):
            return {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-16T14:00:00Z",
                    "rows": [row(open_card, "queued", "2026-09-01", priority=1), row(park_card, "parked", "2026-09-01", priority=1)]}
        return q("OPEN-A", "PARK-A"), q("OPEN-B", "PARK-A")

    def test_r3_a7_a_writer_whose_pair_another_writer_changed_exits_2(self) -> None:
        """r3 A7: two writers interleaved left a pair from neither, and both exited 0. Each writer now reads its pair back: one whose main
        file another writer replaced after it was written exits 2."""
        a, b = self.two_queues()
        code, out, parked, err = self.run_main(a)
        self.assertEqual(code, 0, err)
        b_main = render_roadmap.render_split(b)[0].encode("utf-8")
        real = render_roadmap._put

        def write_bytes(self_path, data, *expect):
            real(self_path, data, *expect)
            if self_path == parked:   # the other writer's main lands after this run's parked write
                real(out, b_main)
        with mock.patch.object(render_roadmap, "_put", write_bytes):
            code, err = self.cli_again_code(out, parked)
        self.assertEqual(code, 2)
        self.assertIn("changed after this run wrote it", err)

    def test_r3_a7_check_reads_one_pair(self) -> None:
        """r3 A7: --check read main from one pair and parked from the next; B's parked bytes equal A's, so both reads matched A. The main
        file is read again after the parked file, and a change between the reads is a failed check."""
        a, b = self.two_queues()
        code, out, parked, err = self.run_main(a)
        self.assertEqual(code, 0, err)
        b_main, b_parked = (t.encode("utf-8") for t in render_roadmap.render_split(b))
        self.assertEqual(b_parked, parked.read_bytes(), "the A7 shape: B's parked file is A's, byte for byte")
        real_read, state = render_roadmap._read_output, {"done": False}

        def read_bytes(self_path, *args):
            if self_path == parked and not state["done"]:   # writer B finishes both writes between the checker's two reads
                state["done"] = True
                out.write_bytes(b_main)
                parked.write_bytes(b_parked)
            return real_read(self_path, *args)
        with mock.patch.object(render_roadmap, "_read_output", read_bytes):
            code, err = self.cli_again(out, parked, "--check")
        self.assertEqual(code, 1)
        self.assertIn("changed during the check", err)

    def test_r3_a9_the_pointer_carries_the_parked_file_digest(self) -> None:
        """r3 A9: the same-run proof was the generated_from text only (whole seconds). The pointer now carries the sha256 of the parked
        text, so a pair mixed from two same-second renders names other bytes; the CRLF checkout of the parked file has the same digest."""
        a, b = self.two_queues()
        main_a, parked_a = render_roadmap.render_split(a)
        b["rows"][1]["card"] = "PARK-B"
        _main_b, parked_b = render_roadmap.render_split(b)
        self.assertIn("(sha256 %s)." % hashlib.sha256(parked_a.encode("utf-8")).hexdigest(), main_a)
        self.assertNotIn(render_roadmap.parked_digest(parked_b), main_a)
        self.assertEqual(render_roadmap.parked_digest(parked_a.replace("\n", "\r\n")), render_roadmap.parked_digest(parked_a))
        tail = main_a.split(PARKED_HEADING_LINE, 1)[1]
        self.assertIsNotNone(_parity.POINTER_RX.fullmatch(tail), tail)
        _parity.RoadmapQueueParityTests().assert_split_pair(main_a, parked_a)
        with self.assertRaises(AssertionError):
            _parity.RoadmapQueueParityTests().assert_split_pair(main_a, parked_b)

    def test_r3_a10_a_backtick_or_angle_bracket_in_a_name_is_escaped_in_the_label(self) -> None:
        """r3 A10: a backtick in the parked file name opened a code span that swallowed the link's closing bracket and destination."""
        self.assertEqual(render_roadmap._md_link("road`map-parked.md"), "[road\\`map-parked.md](road%60map-parked.md)")
        self.assertEqual(render_roadmap._md_link("a<b>.md"), "[a\\<b>.md](a%3Cb%3E.md)")
        main_text, _parked = render_roadmap.render_split(self.EMPTY, "road`map-parked.md")
        pointer = main_text.split(PARKED_HEADING_LINE, 1)[1]
        self.assertEqual(pointer.count("`") - pointer.count("\\`"), 2, "only the `card-queue.json` code span is left unescaped")

    def test_r3_p4_a1_a_bare_out_follows_the_main_file_s_own_pointer(self) -> None:
        """r3 pass 4 A1: a bare --out on a split main whose companion was deleted, or rendered under another name, wrote the single file
        (inline parks, 25687 B). The main file's pointer names its companion, so the pair stays split either way."""
        for companion in ("roadmap-parked.md", "separate.md"):
            with self.subTest(companion=companion):
                code, out, parked, err = self.run_main(self.board(150))
                self.assertEqual(code, 0, err)
                target = out.parent / companion
                if companion == "roadmap-parked.md":
                    parked.unlink()
                else:
                    self.assertEqual(self.cli_again(out, target)[0], 0)
                    parked.unlink()
                code, err = self.bare(out)
                self.assertEqual(code, 0, err)
                main_text = out.read_bytes().decode("utf-8")
                self.assertLessEqual(render_roadmap._budget_size(main_text), ROADMAP_BUDGET_BYTES)
                self.assertIn("Listed in [%s](%s)" % (companion, companion), main_text)
                self.assertEqual(sorted(p.name for p in out.parent.iterdir()), sorted(["q.json", "roadmap.md", companion]))
                self.assertEqual(self.bare(out, "--check")[0], 0)

    def test_r3_p4_a2_a_link_changed_after_the_check_cannot_redirect_the_write(self) -> None:
        """r3 pass 4 A2: the outputs were resolved again at write time, so a parked link switched to the queue after the identity check
        overwrote the queue. Each output is resolved once; the write goes to the file that was checked."""
        root = self.tmp_root()
        out, parked, indep, q = root / "roadmap.md", root / "roadmap-parked.md", root / "indep.md", root / "q.json"
        indep.write_bytes(b"OLD-P\n")
        try:
            os.symlink(indep, parked)
        except (OSError, NotImplementedError) as exc:
            self.skipTest("no symlink here: %s" % exc)
        queue_before = q.read_bytes()
        real_resolve, calls = render_roadmap._resolve, []

        def resolve(path):
            result = real_resolve(path)
            calls.append(path)
            if Path(path) == parked:   # a second process switches the link once the renderer has looked at it
                os.remove(parked)
                os.symlink(q, parked)
            return result
        with mock.patch.object(render_roadmap, "_resolve", resolve):
            code, err = self.cli_again_code(out, parked)
        self.assertEqual(code, 0, err)
        self.assertEqual(q.read_bytes(), queue_before)
        self.assertIn(b"# MLV-App parked product cards", indep.read_bytes())

    def test_r3_p4_a3_an_alias_that_appears_with_the_first_write_is_refused_and_rolled_back(self) -> None:
        """r3 pass 4 A3: two absent names one file only once the first exists (an 8.3 alias, a case-insensitive name); the second write
        replaced the first. Before each write the target is checked against the files already written; the first is rolled back."""
        root = self.tmp_root()
        out, parked = root / "roadmap-long.md", root / "ROADMA~1.MD"
        real_samefile = os.path.samefile

        def samefile(a, b):
            if {Path(a).name, Path(b).name} == {out.name, parked.name}:
                return out.exists()
            return real_samefile(a, b)
        with mock.patch.object(render_roadmap.os.path, "samefile", samefile):
            code, err = self.cli_again_code(out, parked)
        self.assertEqual(code, 2)
        self.assertIn("are one file", err)
        self.assertIn("no output file was changed", err)
        self.assertEqual(sorted(p.name for p in root.iterdir()), ["q.json"])

    def test_r3_p4_a5_the_rollback_never_erases_another_writer_s_pair(self) -> None:
        """r3 pass 4 A5: writer A wrote main; writer B then wrote and verified both files; A's parked open failed before changing a byte.
        A's rollback compared B's files with A's backup and overwrote both. A file holding bytes this run did not write is left as is."""
        a, b = self.two_queues()
        b["rows"][1]["card"] = "PARK-B"
        code, out, parked, err = self.run_main(self.board(10))
        self.assertEqual(code, 0, err)
        (out.parent / "q.json").write_text(json.dumps(a), encoding="utf-8")
        b_main, b_parked = (t.encode("utf-8") for t in render_roadmap.render_split(b))
        real = render_roadmap._put

        def write_bytes(self_path, data, *expect):
            if self_path == parked and b"PARK-A" in data:   # A's parked write: B has finished first, then A's open is refused
                real(out, b_main)
                real(parked, b_parked)
                raise PermissionError("sharing violation (test)")
            return real(self_path, data, *expect)
        with mock.patch.object(render_roadmap, "_put", write_bytes):
            code, err = self.cli_again_code(out, parked)
        self.assertEqual(code, 2)
        self.assertEqual((out.read_bytes(), parked.read_bytes()), (b_main, b_parked))
        self.assertIn("left as another writer wrote them (not restored): %s, %s" % (parked, out), err)

    def test_r3_p4_a6_absent_unreadable_and_changed_are_told_apart(self) -> None:
        """r3 pass 4 A6: a created file whose metadata then read 'access denied' looked absent (lexists), so it was left behind under 'no
        output file was changed'; and a byte-identical file that could not be read back was reported CHANGED."""
        root = self.tmp_root()
        out, parked = root / "roadmap.md", root / "roadmap-parked.md"
        real_write, real_read = render_roadmap._put, render_roadmap._read_output   # (r10) the one output reader

        def write_bytes(self_path, data, *expect):   # case 1: main is created; the parked write is refused
            if self_path == parked:
                raise PermissionError("denied (test)")
            return real_write(self_path, data, *expect)

        def read_bytes(self_path, *args):
            if self_path == out and out.exists():   # once created, the main file cannot be read
                raise PermissionError("read denied (test)")
            return real_read(self_path, *args)
        with mock.patch.object(render_roadmap, "_put", write_bytes), mock.patch.object(render_roadmap, "_read_output", read_bytes):
            code, err = self.cli_again_code(out, parked)
        self.assertEqual(code, 2)
        self.assertIn("could not write", err)
        # (r7 pass 10 A1) a file the rollback cannot read is not proven this run's: it is left and named, never removed blind
        self.assertIn("UNVERIFIED (cannot be read back) %s" % out, err)
        self.assertNotIn("no output file was changed", err)
        self.assertTrue(out.exists(), "a file whose bytes cannot be read is not removed")
        out.unlink()
        parked.write_bytes(b"old-p\n")   # case 2: parked exists; every write and read of it is refused

        def read_bytes2(self_path, *args):
            if self_path == parked and calls["reads"] > 0:
                raise PermissionError("read denied (test)")
            calls["reads"] += self_path == parked
            return real_read(self_path, *args)
        calls = {"reads": 0}
        with mock.patch.object(render_roadmap, "_put", write_bytes), mock.patch.object(render_roadmap, "_read_output", read_bytes2):
            code, err = self.cli_again_code(out, parked)
        self.assertEqual(code, 2)
        self.assertNotIn("CHANGED", err)
        self.assertIn("UNVERIFIED (cannot be read back) %s" % parked, err)
        self.assertEqual(parked.read_bytes(), b"old-p\n")

    def test_r3_p4_a7_a_second_sigint_during_the_restore_is_held(self) -> None:
        """r3 pass 4 A7: a second interrupt delivered at the first restore step escaped before any restore or message. SIGINT is held
        while restoring: every file is restored, the message is printed, then the interrupt is raised."""
        code, out, parked, err = self.run_main(self.board(10))
        self.assertEqual(code, 0, err)
        (out.parent / "q.json").write_text(json.dumps(self.board(12)), encoding="utf-8")
        old_main, old_parked = out.read_bytes(), parked.read_bytes()
        real, state = render_roadmap._put, {"parked": 0}

        def write_bytes(self_path, data, *expect):
            if self_path == parked:
                state["parked"] += 1
                if state["parked"] == 1:
                    real(self_path, data, *expect)   # (r7 pass 9 A3) the write lands in full: a replace leaves all of its bytes or none
                    raise KeyboardInterrupt()
                signal.raise_signal(signal.SIGINT)   # the second Ctrl+C, during the first restore
            return real(self_path, data, *expect)
        err, handler_before = io.StringIO(), signal.getsignal(signal.SIGINT)
        with mock.patch.object(render_roadmap, "_put", write_bytes), contextlib.redirect_stderr(err), self.assertRaises(KeyboardInterrupt):
            render_roadmap.main(["--card-queue", str(out.parent / "q.json"), "--out", str(out), "--parked-out", str(parked)])
        self.assertEqual(state["parked"], 2, "the second interrupt arrived during the parked restore")
        self.assertEqual((out.read_bytes(), parked.read_bytes()), (old_main, old_parked))
        self.assertIn("no output file was changed", err.getvalue())
        self.assertIs(signal.getsignal(signal.SIGINT), handler_before)

    def test_r3_p4_a8_links_are_computed_between_the_resolved_files(self) -> None:
        """r3 pass 4 A8: abspath folded 'hop/..' before following the link 'hop', so both links named the wrong folder; and on Windows an
        extended-length spelling of the same volume was refused as another volume."""
        root = self.tmp_root()
        (root / "other" / "child").mkdir(parents=True)
        out = root / "roadmap.md"
        try:
            os.symlink(root / "other" / "child", root / "hop", target_is_directory=True)
        except (OSError, NotImplementedError) as exc:
            self.skipTest("no symlink here: %s" % exc)
        spelled = root / "hop" / ".." / "parking.md"
        actual = Path(os.path.realpath(spelled))   # POSIX: other/parking.md (the link first); Windows reads '..' lexically: parking.md
        code, err = self.cli_again_code(out, spelled)
        self.assertEqual(code, 0, err)
        self.assertTrue(actual.is_file())
        dest = re.search(r"Listed in \[[^\]]*\]\(([^)]*)\)", out.read_bytes().decode("utf-8")).group(1)
        # (r7 pass 9 A1 sibling) compared as spelled, not case-folded: a fold would pass a link into a same-name folder of another case
        self.assertEqual(os.path.realpath(root / dest), os.path.realpath(actual), "the pointer leads to the file")
        back = re.search(r"in the same run as \[[^\]]*\]\(([^)]*)\)", actual.read_bytes().decode("utf-8")).group(1)
        self.assertEqual(os.path.realpath(actual.parent / back), os.path.realpath(out), "the link back leads to main")
        if os.name != "nt":
            self.assertEqual(dest, "other/parking.md")
        if os.name == "nt":
            code, err = self.cli_again_code(out, Path("\\\\?\\" + str(root / "parked.md")))
            self.assertEqual(code, 0, err)
            self.assertIn("Listed in [parked.md](parked.md)", out.read_bytes().decode("utf-8"))

    def test_r3_p4_a9_a_name_that_is_not_utf8_is_refused(self) -> None:
        """r3 pass 4 A9: a POSIX byte name (p\\xff.md, read as a lone surrogate) passed the name check and quote() raised."""
        root = self.tmp_root()
        self.assertEqual(render_roadmap._name_problem(Path("p\udcff.md")), "is not valid UTF-8")
        for argv in (["--out", str(root / "roadmap.md"), "--parked-out", str(root / "p\udcff.md")],
                     ["--out", str(root / "p\udcff.md"), "--parked-out", str(root / "roadmap.md")]):
            with self.subTest(argv=argv[1][-8:] + argv[3][-8:]):
                self.assertIn("is not valid UTF-8", self.refused(root, *argv))

    def test_r3_p4_a10_a_device_or_folder_output_is_refused(self) -> None:
        """r3 pass 4 A10: NUL, /dev/null or a FIFO keeps no rendered bytes (a FIFO with no reader blocks). Only an absent output or a
        regular file is written; a folder is refused too."""
        root = self.tmp_root()
        (root / "folder.md").mkdir()
        outputs = [root / "folder.md"] + ([Path("NUL")] if os.name == "nt" else [Path("/dev/null")])
        for bad in outputs:
            for argv in (["--out", str(root / "roadmap.md"), "--parked-out", str(bad)], ["--out", str(bad)]):
                with self.subTest(argv=argv):
                    self.assertIn("must name a regular file", self.refused(root, *argv))
        self.assertEqual(sorted(p.name for p in root.iterdir()), ["folder.md", "q.json"])

    def test_r3_p5_a3_an_unreadable_main_is_never_un_split(self) -> None:
        """r3 pass 5 A3: a bare --out whose main file could not be read was taken as 'no pointer' and rendered the single file."""
        code, out, parked, err = self.run_main(self.board(150))
        self.assertEqual(code, 0, err)
        before = (out.read_bytes(), parked.read_bytes())
        real_read, state = render_roadmap._read_output, {"n": 0}

        def read_bytes(self_path, *args):
            if self_path == out and state["n"] == 0:
                state["n"] += 1
                raise PermissionError("denied (test)")
            return real_read(self_path, *args)
        with mock.patch.object(render_roadmap, "_read_output", read_bytes):
            code, err = self.bare(out)
        self.assertEqual(code, 2)
        self.assertIn("to find the parked file it points at", err)
        self.assertEqual((out.read_bytes(), parked.read_bytes()), before)

    def test_r3_p5_a5_an_extended_prefix_stays_when_the_plain_spelling_is_another_file(self) -> None:
        """r3 pass 5 A5: '\\\\?\\C:\\x\\parked.md.' (trailing dot, literal) and 'C:\\x\\parked.md' are two files; the prefix stays."""
        if os.name != "nt":
            self.skipTest("Windows path parsing")
        root = self.tmp_root()
        self.assertEqual(str(render_roadmap._resolve(Path("\\\\?\\" + str(root / "parked.md.")))), "\\\\?\\" + str(root / "parked.md."))
        self.assertEqual(str(render_roadmap._resolve(Path("\\\\?\\" + str(root / "parked.md")))), str(root / "parked.md"))

    def test_r3_p5_a6_the_resolved_name_is_checked_too(self) -> None:
        """r3 pass 5 A6: a plain link name resolving to a name with no link text (not UTF-8, a control character) passed."""
        root = self.tmp_root()
        for bad in ("p\udcff.md", "p\nq.md"):
            with self.subTest(bad=repr(bad)), mock.patch.object(
                    render_roadmap, "_resolve", lambda p, bad=bad: root / bad if Path(p).name == "alias.md" else Path(os.path.realpath(p))):
                err = self.refused(root, "--out", str(root / "roadmap.md"), "--parked-out", str(root / "alias.md"))
                self.assertIn("resolves to", err)
        self.assertEqual(sorted(p.name for p in root.iterdir()), ["q.json"])

    def test_r3_p5_a7_a_sigint_during_the_final_read_back_is_held_until_the_pair_is_written(self) -> None:
        """r3 pass 5 A7: SIGINT was held only inside the rollback; one at the final read-back escaped. It is held for the whole write."""
        code, out, parked, err = self.run_main(self.board(10))
        self.assertEqual(code, 0, err)
        newer = self.board(12)
        (out.parent / "q.json").write_text(json.dumps(newer), encoding="utf-8")
        real_read, state = render_roadmap._read_output, {"sent": False}

        def read_bytes(self_path, *args):
            data = real_read(self_path, *args)
            if self_path == out and data == render_roadmap.render_split(newer)[0].encode("utf-8") and not state["sent"]:
                state["sent"] = True
                signal.raise_signal(signal.SIGINT)   # Ctrl+C during the final read-back
            return data
        err, handler_before = io.StringIO(), signal.getsignal(signal.SIGINT)
        with mock.patch.object(render_roadmap, "_read_output", read_bytes), contextlib.redirect_stderr(err), self.assertRaises(KeyboardInterrupt):
            render_roadmap.main(["--card-queue", str(out.parent / "q.json"), "--out", str(out), "--parked-out", str(parked)])
        self.assertTrue(state["sent"])
        self.assertEqual((out.read_bytes().decode("utf-8"), parked.read_bytes().decode("utf-8")), render_roadmap.render_split(newer))
        self.assertIn("written in full or restored", err.getvalue())
        self.assertIs(signal.getsignal(signal.SIGINT), handler_before)

    def link_to_queue(self, name: Path) -> None:
        """A second process puts a hard link to the queue at `name` (r3 pass 6 A1)."""
        if name.exists():
            os.remove(name)
        try:
            os.link(name.parent / "q.json", name)
        except (OSError, NotImplementedError) as exc:
            self.skipTest("no hard link here: %s" % exc)

    def test_r4_a1_an_output_linked_to_the_queue_after_the_checks_is_never_written(self) -> None:
        """r3 pass 6 A1: the alias check before each write compared the target only with the outputs already written. A hard link from an
        output name to the queue, made after main()'s identity checks (or after the backups), got the Markdown and the queue was lost.
        Every write first compares its target with the queue too; the outputs already written are rolled back."""
        real_split, real_render, real_write = render_roadmap.render_split, render_roadmap.render, render_roadmap._put
        for when in ("after the checks", "after the backups", "single file"):
            with self.subTest(when=when):
                root = self.tmp_root()
                out, parked, q = root / "roadmap.md", root / "roadmap-parked.md", root / "q.json"
                queue_before = q.read_bytes()

                def split(*args, **kwargs):
                    self.link_to_queue(parked)
                    return real_split(*args, **kwargs)

                def render(*args, **kwargs):
                    self.link_to_queue(out)
                    return real_render(*args, **kwargs)

                def write_bytes(self_path, data, *expect):
                    if self_path == out:   # main's write: the backups were taken, parked is next
                        self.link_to_queue(parked)
                    return real_write(self_path, data, *expect)
                if when == "after the checks":
                    with mock.patch.object(render_roadmap, "render_split", split):
                        code, err = self.cli_again_code(out, parked)
                elif when == "after the backups":
                    with mock.patch.object(render_roadmap, "_put", write_bytes):
                        code, err = self.cli_again_code(out, parked)
                else:
                    with mock.patch.object(render_roadmap, "render", render):
                        code, err = self.bare(out)
                self.assertEqual(code, 2, err)
                self.assertEqual(q.read_bytes(), queue_before, "the queue keeps its bytes")
                self.assertIn("is the --card-queue file", err)
                if when != "single file":
                    self.assertFalse(out.exists(), "the main file written first is rolled back")

    def test_r4_a1_sibling_the_rollback_never_restores_into_the_queue(self) -> None:
        """r3 pass 6 A1 sibling (rollback at :794): main is replaced by a hard link to the queue, and the queue cut to zero bytes (a
        prefix of every render), before the rollback. Restoring main's old bytes would write them into the queue."""
        root = self.tmp_root()
        out, parked, q = root / "roadmap.md", root / "roadmap-parked.md", root / "q.json"
        out.write_bytes(b"OLD-M\n")
        real_put = render_roadmap._put

        def write_bytes(self_path, data, *expect):
            if self_path == parked:
                self.link_to_queue(out)
                q.write_bytes(b"")   # the test's own cut of the queue, not the renderer's write seam
                raise PermissionError("denied (test)")
            return real_put(self_path, data, *expect)
        with mock.patch.object(render_roadmap, "_put", write_bytes):
            code, err = self.cli_again_code(out, parked)
        self.assertEqual(code, 2, err)
        self.assertEqual(q.read_bytes(), b"", "the queue is never restored into")
        self.assertIn("left as another writer wrote them (not restored): %s" % out, err)

    def test_r4_a4_a_name_win32_reads_as_another_file_is_a_typed_refusal(self) -> None:
        """r3 pass 6 A4: an extended-prefix output whose plain spelling is another file (a '.' or ' ' at a name's end) kept its prefix,
        and the relative link to the plain main file was refused as 'another volume'. Such a name is refused for what it is; a prefix
        that changes nothing is dropped, so its link works."""
        if os.name != "nt":
            self.skipTest("Windows path parsing")
        root = self.tmp_root()
        for tail in ("parking.md.", "parking.md ", "hop.\\parking.md"):
            for flag in ("--parked-out", "--out"):
                with self.subTest(tail=tail, flag=flag):
                    bad = "\\\\?\\" + str(root / tail)
                    argv = (["--out", str(root / "roadmap.md"), "--parked-out", bad] if flag == "--parked-out"
                            else ["--out", bad, "--parked-out", str(root / "roadmap-parked.md")])
                    err = self.refused(root, *argv, "--check")
                    self.assertIn("%s must name a plain file" % flag, err)
                    self.assertIn("Win32 reads as another file", err)
                    self.assertNotIn("same volume", err)
        self.assertEqual(sorted(p.name for p in root.iterdir()), ["q.json"])
        out, parked = root / "roadmap.md", "\\\\?\\" + str(root / "parking.md")
        self.assertEqual(self.cli_again_code(out, Path(parked))[0], 0)
        self.assertIn("Listed in [parking.md](parking.md)", out.read_text(encoding="utf-8"))
        self.assertEqual(self.cli_again_code(out, Path(parked), "--check")[0], 0)

    @contextlib.contextmanager
    def race_after(self, name: str, victim: Path, q: Path):
        """Patch render_roadmap.<name> (an identity check or a content check) so that, right after it answers for `victim` the first time,
        a second process that is not a renderer hard-links the queue to the victim's name; the answer is returned unchanged, as the
        check saw it before the link (r4 pass 7 A1: a check by name, then an open by name, keeps a window between them)."""
        real, state = getattr(render_roadmap, name), {"fired": False}

        def checked(target, *rest):
            result = real(target, *rest)
            if Path(target) == victim and not state["fired"]:
                state["fired"] = True
                self.link_to_queue(victim)
            return result
        with mock.patch.object(render_roadmap, name, checked):
            yield state

    @contextlib.contextmanager
    def write_then_fail(self, victim: Path):
        """The write of `victim` lands in full, then raises PermissionError (so a rollback has `victim` to restore)."""
        real, state = render_roadmap._put, {"failed": False}

        def put(target, data, *expect):
            real(target, data, *expect)
            if Path(target) == victim and not state["failed"]:
                state["failed"] = True
                raise PermissionError("denied (test)")
        with mock.patch.object(render_roadmap, "_put", put):
            yield

    @contextlib.contextmanager
    def fail_before_write(self, victim: Path):
        """The identity check of `victim` raises PermissionError the first time: every file before it was written, `victim` not."""
        real, state = render_roadmap._is_queue, {"failed": False}

        def checked(target, queue):
            if Path(target) == victim and not state["failed"]:
                state["failed"] = True
                raise PermissionError("denied (test)")
            return real(target, queue)
        with mock.patch.object(render_roadmap, "_is_queue", checked):
            yield

    def test_r5_a1_a_hard_link_made_between_the_check_and_the_write_never_reaches_the_queue(self) -> None:
        """r4 pass 7 A1: _is_queue (and _this_run_wrote) ran, then the output was opened by NAME; a hard link queue <-> output made by a
        non-renderer process in between made the open write through to the queue, for the main write and for the rollback's restore, for
        --out and for --parked-out. Every write and every restore now replaces the directory entry (a temp file in the same folder, then
        os.replace), so the new name never reaches the inode behind the old one. The queue keeps its bytes in all four timings. (r9 pass 14
        A1) The link changes what the output name holds after the backup (or after this run wrote it), so the write and the restore now
        refuse it as another writer's file and keep it: exit 2, the queue untouched, never written through."""
        for when in ("write", "restore"):
            for flag in ("--out", "--parked-out"):
                with self.subTest(when=when, flag=flag):
                    root = self.tmp_root()
                    out, parked, q = root / "roadmap.md", root / "roadmap-parked.md", root / "q.json"
                    victim = out if flag == "--out" else parked
                    if when == "restore":
                        self.assertEqual(self.cli_again_code(out, parked)[0], 0)
                        q.write_text(json.dumps(self.board(12)), encoding="utf-8")
                    old = {p: p.read_bytes() for p in (out, parked) if p.exists()}
                    queue_before = q.read_bytes()
                    if when == "write":
                        with self.race_after("_is_queue", victim, q) as state:
                            code, err = self.cli_again_code(out, parked)
                        self.assertEqual(code, 2, err)
                        self.assertIn("another writer", err)
                    else:
                        failing = self.write_then_fail(parked) if victim == parked else self.fail_before_write(parked)
                        with failing, self.race_after("_this_run_wrote", victim, q) as state:
                            code, err = self.cli_again_code(out, parked)
                        self.assertEqual(code, 2, err)
                        self.assertNotIn("no output file was changed", err)
                        others = {p: b for p, b in old.items() if p != victim}
                        self.assertEqual({p: p.read_bytes() for p in others}, others, "the other output is restored")
                    self.assertTrue(state["fired"], "the second process got its window")
                    self.assertEqual(q.read_bytes(), queue_before, "the queue keeps its bytes")
                    self.assertEqual([p.name for p in root.iterdir() if p.name.startswith(".")], [], "no temp file left")

    def test_r5_a1_the_single_file_write_is_closed_too(self) -> None:
        """r4 pass 7 A1 sibling: the single file (no --parked-out) was written through the same open-by-name."""
        root = self.tmp_root()
        out, q = root / "roadmap.md", root / "q.json"
        queue_before = q.read_bytes()
        with self.race_after("_is_queue", out, q) as state:
            code, err = self.bare(out)
        self.assertEqual(code, 2, err)   # (r9 pass 14 A1) another writer's file at the output name is kept, never replaced
        self.assertTrue(state["fired"])
        self.assertEqual(q.read_bytes(), queue_before)

    def test_r5_a1_a_write_that_fails_leaves_no_temp_file_and_the_old_bytes(self) -> None:
        """r4 pass 7 A1 route: the temp file is removed on every failure path (a failed os.replace, a failed write)."""
        code, out, parked, err = self.run_main(self.board(150))
        self.assertEqual(code, 0, err)
        (out.parent / "q.json").write_text(json.dumps(self.board(152)), encoding="utf-8")
        before = (out.read_bytes(), parked.read_bytes())
        for seam in ("replace", "fsync"):
            with self.subTest(seam=seam):
                real = getattr(os, seam)

                def failing(*args, real=real, **kwargs):
                    raise PermissionError("denied (test)")
                with mock.patch.object(render_roadmap.os, seam, failing):
                    code, err = self.cli_again_code(out, parked)
                self.assertEqual(code, 2, err)
                self.assertEqual((out.read_bytes(), parked.read_bytes()), before)
                self.assertEqual(sorted(p.name for p in out.parent.iterdir()), ["q.json", "roadmap-parked.md", "roadmap.md"])

    def read_only(self, *paths: Path) -> None:
        """Give each file the read-only bit (FILE_ATTRIBUTE_READONLY on Windows) and clear it again at cleanup."""
        for path in paths:
            os.chmod(path, stat.S_IREAD)
            self.addCleanup(lambda p=path: os.path.exists(p) and os.chmod(p, stat.S_IREAD | stat.S_IWRITE))

    def test_r6_dc07_a_read_only_output_fails_closed_and_leaves_no_temp_file(self) -> None:
        """Catalogue row DC-07 (opus r5 blocker): a read-only output under the temp + os.replace writer. _put copies the output's mode
        onto its temp file, so on Windows the temp is read-only too; os.replace onto the read-only name fails (ERROR_ACCESS_DENIED), and
        the cleanup's unlink of the read-only temp failed as well and was swallowed, leaving a `.render_roadmap-*.tmp` beside the output on
        every run. Expected: exit 2, the old bytes, no temp file left, for the main write (read-only --out), for the write after it (a
        read-only --parked-out, so the main file is written and then restored) and for the single file. No write is mocked: the
        read-only bit is real. (POSIX renames over a read-only name, so there the write lands and only the no-temp clause applies.)"""
        for case in ("main", "parked", "single"):
            with self.subTest(case=case):
                code, out, parked, err = self.run_main(self.board(150))
                self.assertEqual(code, 0, err)
                (out.parent / "q.json").write_text(json.dumps(self.board(152)), encoding="utf-8")
                names = ["q.json", "roadmap-parked.md", "roadmap.md"]
                if case == "single":   # a single file, not a split main (whose pointer a bare --out follows)
                    parked.unlink()
                    out.unlink()
                    (out.parent / "q.json").write_text(json.dumps(self.board(150)), encoding="utf-8")
                    code, err = self.bare(out)
                    self.assertEqual(code, 0, err)
                    (out.parent / "q.json").write_text(json.dumps(self.board(152)), encoding="utf-8")
                    names.remove("roadmap-parked.md")
                files = [out] if case == "single" else [out, parked]
                before = [p.read_bytes() for p in files]
                self.read_only(parked if case == "parked" else out)
                code, err = self.bare(out) if case == "single" else self.cli_again_code(out, parked)
                self.assertEqual(sorted(p.name for p in out.parent.iterdir()), names, "no temp file left")
                if os.name == "nt":
                    self.assertEqual(code, 2, err)
                    self.assertIn("no output file was changed", err)
                    self.assertEqual([p.read_bytes() for p in files], before)
                else:
                    self.assertEqual(code, 0, err)

    def test_r6_dc07_a_restore_onto_a_read_only_name_leaves_no_temp_file(self) -> None:
        """DC-07 at the rollback's restore (_put of the old bytes): the parked write fails on a real read-only file, and the main file,
        already written, is made read-only before its restore (a seam on _this_run_wrote, which runs just before the restore; _put and
        os.replace are not mocked). The restore cannot replace a read-only name on Windows, so the message names the main file CHANGED,
        and its temp file is removed, not left behind."""
        if os.name != "nt":
            self.skipTest("Windows: os.replace onto a read-only name fails only there")
        code, out, parked, err = self.run_main(self.board(150))
        self.assertEqual(code, 0, err)
        (out.parent / "q.json").write_text(json.dumps(self.board(152)), encoding="utf-8")
        self.read_only(parked)
        real, state = render_roadmap._this_run_wrote, {"fired": False}

        def checked(target, data, *ident):
            if Path(target) == out and not state["fired"]:
                state["fired"] = True
                self.read_only(out)
            return real(target, data, *ident)
        with mock.patch.object(render_roadmap, "_this_run_wrote", checked):
            code, err = self.cli_again_code(out, parked)
        self.assertTrue(state["fired"], "the restore of the main file was reached")
        self.assertEqual(code, 2, err)
        self.assertIn("CHANGED %s" % out, err)
        self.assertEqual(sorted(p.name for p in out.parent.iterdir()), ["q.json", "roadmap-parked.md", "roadmap.md"], "no temp file left")

    def test_r6_dc07_sibling_the_rollback_removes_a_new_file_it_made_read_only(self) -> None:
        """DC-07 sibling (the rollback's other cleanup): a main file that did not exist is removed when the parked write fails. _put
        gives a new file 0o666 & ~umask, so under a umask that drops the write bit the file this run created is read-only, and on Windows
        the rollback's unlink of it failed (swallowed): the run said CHANGED and left a main file that no render paired. Expected: exit 2,
        no output file changed, the main file absent again and no temp file left."""
        if os.name != "nt":
            self.skipTest("Windows: unlinking a read-only file fails only there")
        code, out, parked, err = self.run_main(self.board(150))
        self.assertEqual(code, 0, err)
        out.unlink()
        parked_before = parked.read_bytes()
        self.read_only(parked)
        umask = os.umask(0o222)
        try:
            code, err = self.cli_again_code(out, parked)
        finally:
            os.umask(umask)
        self.addCleanup(lambda: out.exists() and os.chmod(out, stat.S_IREAD | stat.S_IWRITE))
        self.assertEqual(code, 2, err)
        self.assertIn("no output file was changed", err)
        self.assertFalse(out.exists(), "the main file this run created is removed")
        self.assertEqual(parked.read_bytes(), parked_before)
        self.assertEqual(sorted(p.name for p in out.parent.iterdir()), ["q.json", "roadmap-parked.md"], "no temp file left")

    def test_r6_pass8_a1_a_same_second_mixed_pair_is_the_later_render_byte_for_byte(self) -> None:
        """r6 pass 8 A1 (DISTINGUISH): main from B with parked from A passes --check against B. That is not a pair from two renders: A's
        parked bytes ARE B's (the open card is rendered only in the main file), so the mixed pair equals B's own render byte for byte."""
        a, b = self.two_queues()
        main_b, parked_b = render_roadmap.render_split(b)
        self.assertEqual(render_roadmap.render_split(a)[1], parked_b)
        root = self.tmp_root()
        out, parked = root / "roadmap.md", root / "roadmap-parked.md"
        (root / "q.json").write_text(json.dumps(b), encoding="utf-8")
        self.assertEqual(self.cli_again_code(out, parked)[0], 0)
        self.assertEqual((out.read_text(encoding="utf-8"), parked.read_text(encoding="utf-8")), (main_b, parked_b))

    def test_r6_pass8_a2_an_unreadable_read_back_is_not_reported_changed(self) -> None:
        """r6 pass 8 A2: a reader that denied read sharing during the final read-back made the run say the file 'changed after this run
        wrote it'. Every write landed, so the message says it cannot be read back (exit 2) and the pair is this render."""
        code, out, parked, err = self.run_main(self.board(150))
        self.assertEqual(code, 0, err)
        (out.parent / "q.json").write_text(json.dumps(self.board(152)), encoding="utf-8")
        real_put, real_read, state = render_roadmap._put, render_roadmap._read_output, {"written": 0, "fired": False}

        def put(target, data, *expect):
            real_put(target, data, *expect)
            state["written"] += 1

        def read_bytes(self_path, *args):
            if state["written"] == 2 and self_path == parked and not state["fired"]:
                state["fired"] = True
                raise PermissionError("sharing violation (test)")
            return real_read(self_path, *args)
        with mock.patch.object(render_roadmap, "_put", put), mock.patch.object(render_roadmap, "_read_output", read_bytes):
            code, err = self.cli_again_code(out, parked)
        self.assertTrue(state["fired"])
        self.assertEqual(code, 2, err)
        self.assertIn("was written but cannot be read back to confirm it", err)
        self.assertNotIn("changed after this run wrote it", err)
        self.assertEqual(self.cli_again_code(out, parked, "--check")[0], 0, "the pair on disk is this render")

    def test_r6_pass8_a3_a_temp_file_another_process_holds_is_named_not_left_silently(self) -> None:
        """r6 pass 8 A3: a watcher holding the temp file without delete sharing makes even the DC-07 removal fail. The renderer cannot
        delete a file another process holds, so it names the file it had to leave (a warning) instead of leaving it silently."""
        if os.name != "nt":
            self.skipTest("Windows: os.replace onto a read-only name fails only there")
        code, out, parked, err = self.run_main(self.board(150))
        self.assertEqual(code, 0, err)
        (out.parent / "q.json").write_text(json.dumps(self.board(152)), encoding="utf-8")
        self.read_only(out)

        def held(name, *rest, **kwargs):
            raise PermissionError(32, "The process cannot access the file because it is being used by another process (test)", name)
        with mock.patch.object(render_roadmap.os, "unlink", held):
            code, err = self.cli_again_code(out, parked)
        self.assertEqual(code, 2, err)
        self.assertIn("no output file was changed", err)
        left = [p.name for p in out.parent.iterdir() if p.name.startswith(".render_roadmap-")]
        self.assertEqual(len(left), 1, left)
        self.assertIn("warning: could not remove the temp file", err)
        self.assertIn(left[0], err)

    def test_r6_pass8_a4_a5_a_name_win32_reads_as_another_file_or_a_device_is_refused(self) -> None:
        """r6 pass 8 A4, A5: 'roadmap.md.' and 'roadmap-parked.md ' (no extended prefix) and 'NUL.md' passed every check ('NUL.md' is the
        NUL device, so --check said 'is missing'); a '\\\\?\\GLOBALROOT' path raised a traceback in realpath. Each is a typed exit 2 and
        nothing is written, in either output slot."""
        if os.name != "nt":
            self.skipTest("Windows path parsing")
        root = self.tmp_root()
        main, side = str(root / "roadmap.md"), str(root / "roadmap-parked.md")
        bad = [str(root / "roadmap.md."), str(root / "roadmap-parked.md "), str(root / "NUL.md")]
        if not hasattr(os.path, "isreserved"):
            bad = []   # Python < 3.13 has no Win32 name rules; the GLOBALROOT case below still applies
        for name in bad:
            for flag in ("--out", "--parked-out"):
                with self.subTest(name=name, flag=flag):
                    argv = ["--out", name, "--parked-out", side] if flag == "--out" else ["--out", main, "--parked-out", name]
                    for extra in ((), ("--check",)):
                        err = self.refused(root, *argv, *extra)
                        self.assertIn("%s must name a plain file" % flag, err)
                        self.assertIn("Win32 reads as another file or a device", err)
        for flag in ("--out", "--parked-out"):
            with self.subTest(name="GLOBALROOT", flag=flag):
                dev = "\\\\?\\GLOBALROOT\\Device\\Null"
                argv = ["--out", dev, "--parked-out", side] if flag == "--out" else ["--out", main, "--parked-out", dev]
                err = self.refused(root, *argv, "--check")
                self.assertIn("%s must name a" % flag, err)
                self.assertNotIn("Traceback", err)
        self.assertEqual(sorted(p.name for p in root.iterdir()), ["q.json"])

    def test_r6_pass9_a4_a_cancelled_segment_is_not_checked_and_a5_the_rules_hold_without_isreserved(self) -> None:
        """r6 pass 9 A4: 'docs\\discard.\\..\\roadmap.md' names docs\\roadmap.md, but the reserved check scanned the cancelled segment and
        refused it. A5: on Python 3.12 (no os.path.isreserved) 'roadmap.md.' passed. The check now reads the reduced path, and the Win32
        rules are written out, so they hold with os.path.isreserved removed."""
        if os.name != "nt":
            self.skipTest("Windows path parsing")
        code, out, parked, err = self.run_main(self.board(10))
        self.assertEqual(code, 0, err)
        for seg in ("discard.", "discard ", "discard"):
            with self.subTest(seg=seg):
                spelled = str(out.parent / seg / ".." / "roadmap.md")
                code, err = self.cli_again_code(Path(spelled), parked, "--check")
                self.assertEqual(code, 0, err)
        with mock.patch.object(render_roadmap.os.path, "isreserved", None, create=True):
            for name, flag in (("roadmap.md.", "--out"), ("NUL.md", "--parked-out")):
                with self.subTest(no_isreserved=name):
                    argv = (["--out", str(out.parent / name), "--parked-out", str(parked)] if flag == "--out"
                            else ["--out", str(out), "--parked-out", str(out.parent / name)])
                    self.assertIn("Win32 reads as another file or a device", self.refused(out.parent, *argv, "--check"))

    def test_r6_pass9_a5_the_written_out_rules_match_os_path_isreserved(self) -> None:
        """Differential check of _reserved against the stdlib oracle (os.path.isreserved, Python 3.13+) over generated names: every
        device name with and without an extension, case and trailing-space variants, a trailing '.' or ' ', reserved characters, and plain
        names that only look close."""
        if os.name != "nt" or not hasattr(os.path, "isreserved"):
            self.skipTest("needs Windows and os.path.isreserved")
        stems = sorted(render_roadmap._WIN32_DEVICES) + ["COM0", "LPT0", "COM10", "NULL", "CONX", "roadmap", "aux_", "a", "com1x"]
        names = set()
        for stem in stems:
            for variant in (stem, stem.lower(), stem.title(), stem + " ", " " + stem):
                for tail in ("", ".md", ".md.", ".", " ", ". ", ".tar.gz", " .md"):
                    names.add(variant + tail)
        names |= {"a%sb.md" % c for c in '"*<>?|'} | {"roadmap.md", "roadmap-parked.md", "x..md", ".hidden", "..md"}
        mismatched = []
        for name in sorted(names):
            path = "C:\\docs\\" + name
            if render_roadmap._reserved(Path(path)) != os.path.isreserved(path):
                mismatched.append((name, os.path.isreserved(path)))
        self.assertGreater(len(names), 400)
        self.assertEqual(mismatched, [])

    def test_r6_pass9_a2_a_held_sigint_after_a_failed_restore_does_not_claim_every_output_was_restored(self) -> None:
        """r6 pass 9 A2: a Ctrl+C held while the parked write failed and the main file's restore failed too printed CHANGED, then
        'every output was written in full or restored'. And a Ctrl+C held during a read-back that could not read was lost to _die's exit
        2. The interrupt line now says not every output is confirmed, and the held Ctrl+C is raised after _die's message."""
        code, out, parked, err = self.run_main(self.board(10))
        self.assertEqual(code, 0, err)
        (out.parent / "q.json").write_text(json.dumps(self.board(12)), encoding="utf-8")
        real_put, state = render_roadmap._put, {"n": 0}

        def put(target, data, *expect):
            state["n"] += 1
            if state["n"] == 1:
                return real_put(target, data, *expect)   # the main file is written
            if state["n"] == 2:
                signal.raise_signal(signal.SIGINT)   # Ctrl+C while the parked write fails
            raise PermissionError("denied (test)")   # the parked write, then the main file's restore
        err = io.StringIO()
        with mock.patch.object(render_roadmap, "_put", put), contextlib.redirect_stderr(err), self.assertRaises(KeyboardInterrupt):
            render_roadmap.main(["--card-queue", str(out.parent / "q.json"), "--out", str(out), "--parked-out", str(parked)])
        self.assertIn("CHANGED %s" % out, err.getvalue())
        self.assertIn("not every output is confirmed", err.getvalue())
        self.assertNotIn("every output was written in full or restored", err.getvalue())
        real_read, sent = render_roadmap._read_output, {"n": 0}

        def read_bytes(self_path, *args):
            if self_path == parked and sent["n"] == 1:
                sent["n"] = 2
                signal.raise_signal(signal.SIGINT)
                raise PermissionError("sharing violation (test)")
            return real_read(self_path, *args)

        def put2(target, data, *expect):
            real_put(target, data, *expect)
            if target == parked:
                sent["n"] = 1   # both written: the next read of the parked file is the read-back
        err = io.StringIO()
        with mock.patch.object(render_roadmap, "_put", put2), mock.patch.object(render_roadmap, "_read_output", read_bytes), \
                contextlib.redirect_stderr(err), self.assertRaises(KeyboardInterrupt):
            render_roadmap.main(["--card-queue", str(out.parent / "q.json"), "--out", str(out), "--parked-out", str(parked)])
        self.assertEqual(sent["n"], 2)
        self.assertIn("cannot be read back to confirm it", err.getvalue())
        self.assertIn("not every output is confirmed", err.getvalue())

    def test_r6_pass8_a6_an_unreadable_output_under_check_keeps_status_1_and_is_not_called_missing(self) -> None:
        """r6 pass 8 A6: under --check a main file that cannot be read (a handle that denies read sharing) made the bare route exit 2 and
        the explicit route say the existing file 'is missing'. Both keep the comparison status 1 and say it cannot be read."""
        code, out, parked, err = self.run_main(self.board(150))
        self.assertEqual(code, 0, err)
        real_read = render_roadmap._read_output   # (r10) the one output reader

        def read_bytes(self_path, *args):
            if self_path == out:
                raise PermissionError("sharing violation (test)")
            return real_read(self_path, *args)
        for route in ("bare", "explicit"):
            with self.subTest(route=route):
                with mock.patch.object(render_roadmap, "_read_output", read_bytes):
                    code, err = self.bare(out, "--check") if route == "bare" else self.cli_again_code(out, parked, "--check")
                self.assertEqual(code, 1, err)
                self.assertIn("cannot be read", err)
                self.assertNotIn("is missing", err)
        with mock.patch.object(render_roadmap, "_read_output", read_bytes):
            code, err = self.bare(out)
        self.assertEqual(code, 2, "a write still refuses to un-split a main file it cannot read")
        self.assertIn("no output file was changed", err)

    def test_r7_pass9_a1_links_keep_the_case_of_each_folder(self) -> None:
        """r6 pass 9 A1: ntpath.relpath compares folders case-insensitively, so with case-sensitive NTFS folders A and a the main file
        A\\roadmap.md pointed at roadmap-parked.md beside itself instead of ../a/roadmap-parked.md, and a bare refresh then wrote
        A\\roadmap-parked.md. _link compares the RESOLVED folders as spelled (realpath gives an existing folder its on-disk case); only the
        drive is read without case. Plain strings: no case-sensitive folder is needed."""
        root = Path(os.path.abspath(os.sep)) / "roadmap-review"
        out, parked = root / "A" / "roadmap.md", root / "a" / "roadmap-parked.md"
        self.assertEqual(render_roadmap._link(parked, out), "../a/roadmap-parked.md")
        self.assertEqual(render_roadmap._link(out, parked), "../A/roadmap.md")
        self.assertEqual(render_roadmap._link(root / "A" / "roadmap-parked.md", out), "roadmap-parked.md", "the control")
        if os.name == "nt":   # a drive letter is one drive whatever its case
            self.assertEqual(render_roadmap._link(Path("c:\\r\\p.md"), Path("C:\\r\\m.md")), "p.md")
            with self.assertRaises(ValueError):
                render_roadmap._link(Path("D:\\r\\p.md"), Path("C:\\r\\m.md"))

    def test_r7_pass9_a1_the_link_matches_a_case_sensitive_oracle(self) -> None:
        """r6 pass 9 A1, differential (FIX-ROUND-CLASS-SWEEP-1 item 4): over generated folder pairs whose names differ only in case,
        _link equals posixpath.relpath on the same components (an exact, case-sensitive oracle), and following the link from the main
        file's folder, component by component, lands on the target's components exactly."""
        rng = random.Random(20261219)
        root = Path(os.path.abspath(os.sep))
        checked = 0
        for _ in range(600):
            t_parts = ["".join(rng.choice("aAbB") for _c in range(rng.randint(1, 2))) for _d in range(rng.randint(0, 3))]
            f_parts = ["".join(rng.choice("aAbB") for _c in range(rng.randint(1, 2))) for _d in range(rng.randint(0, 3))]
            target, from_file = root.joinpath(*t_parts, "p.md"), root.joinpath(*f_parts, "m.md")
            oracle = posixpath.relpath("/" + "/".join(t_parts + ["p.md"]), "/" + "/".join(f_parts))
            link = render_roadmap._link(target, from_file)
            self.assertEqual(link, oracle, (t_parts, f_parts))
            walked = list(f_parts)
            for step in link.split("/"):
                if step == "..":
                    walked.pop()
                else:
                    walked.append(step)
            self.assertEqual(walked, t_parts + ["p.md"], (t_parts, f_parts))
            checked += 1
        self.assertEqual(checked, 600)

    def test_r7_pass9_a1_sibling_identity_does_not_fold_case(self) -> None:
        """r6 pass 9 A1 sibling (_identity, :658-668): roadmap.md and ROADMAP.md in one case-sensitive folder are two files, and the
        case fold read them as one. Identity is the resolved spelling; one file under two spellings is still one: realpath gives an
        existing file its on-disk case, a hard link or an alias is caught by samefile, and two absent spellings that a case-insensitive
        folder reads as one are caught when the first is written (the _Collision check in _write_held)."""
        root = self.tmp_root()
        self.assertNotEqual(render_roadmap._identity(root / "roadmap.md"), render_roadmap._identity(root / "ROADMAP.md"))
        (root / "roadmap.md").write_bytes(b"x\n")
        insensitive = os.path.exists(root / "ROADMAP.md")   # a case-insensitive folder (the default on Windows and macOS)
        if not insensitive:   # a case-sensitive folder: one of the two exists, so they are two files
            self.assertFalse(render_roadmap._same_file(render_roadmap._resolve(root / "roadmap.md"), render_roadmap._resolve(root / "ROADMAP.md")))
            (root / "ROADMAP.md").write_bytes(b"y\n")
            self.assertFalse(render_roadmap._same_file(render_roadmap._resolve(root / "roadmap.md"), render_roadmap._resolve(root / "ROADMAP.md")))
            return
        self.assertTrue(render_roadmap._same_file(render_roadmap._resolve(root / "ROADMAP.md"), render_roadmap._resolve(root / "roadmap.md")))
        code, err = self.cli_again_code(root / "roadmap.md", root / "ROADMAP.md")
        self.assertEqual(code, 2, err)
        self.assertIn("--parked-out must name a different file than --out", err)
        self.assertEqual((root / "roadmap.md").read_bytes(), b"x\n")
        (root / "roadmap.md").unlink()   # both absent: refused too (r7 pass 10 A3, test_r7_pass10_a3_...)
        code, err = self.cli_again_code(root / "roadmap.md", root / "ROADMAP.md")
        self.assertEqual(code, 2, err)
        self.assertEqual(sorted(p.name for p in root.iterdir()), ["q.json"])

    def editor_writes_main(self, out: Path, parked: Path, state: dict):
        """_put seam: the main write lands; then, before the parked write fails, an editor (not a renderer) writes the first line of this
        run's main bytes (b'# MLV-App product roadmap' and its line end) into the main file by name, a complete short file, and finishes
        before the rollback reads it. state['editor'] holds the bytes the editor wrote."""
        real = render_roadmap._put

        def put(target, data, *expect):
            if Path(target) == parked:
                state["editor"] = out.read_bytes().split(b"\n", 1)[0] + b"\n"
                self.assertTrue(out.read_bytes().startswith(state["editor"]), "a prefix of this run's main bytes")
                out.write_bytes(state["editor"])
                raise PermissionError("denied (test)")
            return real(target, data, *expect)
        return mock.patch.object(render_roadmap, "_put", put)

    def test_r7_pass9_a3_an_editor_s_prefix_of_this_run_s_output_is_left_alone(self) -> None:
        """r6 pass 9 A3: _this_run_wrote counted any prefix of this run's bytes as its own ('a write cut off'). Since r5 every write is a
        temp file plus os.replace, so a file this run wrote holds all of its bytes or none: a prefix is another writer's complete file
        (an editor that wrote b'# MLV-App product roadmap\\n'), and the rollback restored OLD-M over it, or deleted it when main was new,
        and said no output file was changed. A file holding anything but exactly this run's bytes is left as is and named."""
        for initial in (b"OLD-M\n", None):
            with self.subTest(main_existed=initial is not None):
                root = self.tmp_root()
                out, parked = root / "roadmap.md", root / "roadmap-parked.md"
                if initial is not None:
                    out.write_bytes(initial)
                parked.write_bytes(b"OLD-P\n")
                state = {}
                with self.editor_writes_main(out, parked, state):
                    code, err = self.cli_again_code(out, parked)
                self.assertEqual(code, 2, err)
                self.assertTrue(state["editor"].startswith(b"# MLV-App product roadmap"))
                self.assertEqual(out.read_bytes(), state["editor"], "the editor's file is neither restored over nor deleted")
                self.assertEqual(parked.read_bytes(), b"OLD-P\n")
                self.assertIn("left as another writer wrote them (not restored): %s" % out, err)
        self.assertTrue(render_roadmap._this_run_wrote(out, out.read_bytes()), "exactly this run's bytes are this run's")
        self.assertFalse(render_roadmap._this_run_wrote(out, out.read_bytes() + b"more"), "a prefix of them is not")

    def editor_then(self, out: Path, parked: Path, unreadable: bool, sigint: bool):
        """Seams for r7 pass 10 A1/A2: the main write lands; an editor then saves EDITOR\\n into the main file; the parked write raises
        PermissionError (with a Ctrl+C delivered there when `sigint`); from then on every read of the main file is refused when
        `unreadable` (a replace or a removal would still succeed)."""
        real_put, real_read, state = render_roadmap._put, render_roadmap._read_output, {"edited": False}

        def put(target, data, *expect):
            if Path(target) == parked and not state["edited"]:
                out.write_bytes(b"EDITOR\n")
                state["edited"] = True
                if sigint:
                    signal.raise_signal(signal.SIGINT)
                raise PermissionError("denied (test)")
            return real_put(target, data, *expect)

        def read_bytes(self_path, *args):
            if unreadable and state["edited"] and self_path == out:
                raise PermissionError("read denied (test)")
            return real_read(self_path, *args)
        stack = contextlib.ExitStack()
        stack.enter_context(mock.patch.object(render_roadmap, "_put", put))
        stack.enter_context(mock.patch.object(render_roadmap, "_read_output", read_bytes))
        return stack

    def test_r7_pass10_a1_a_file_the_rollback_cannot_read_is_never_restored_over_or_removed(self) -> None:
        """r7 pass 10 A1: _this_run_wrote read 'cannot be read' as 'this run's', so an editor's EDITOR\\n that denied reads was restored
        over with OLD-M (or removed when the main file was new) and the run said no output file was changed. Bytes the rollback cannot
        read are not proven this run's: the file is left as it is and named UNVERIFIED."""
        for initial in (b"OLD-M\n", None):
            with self.subTest(main_existed=initial is not None):
                root = self.tmp_root()
                out, parked = root / "roadmap.md", root / "roadmap-parked.md"
                if initial is not None:
                    out.write_bytes(initial)
                parked.write_bytes(b"OLD-P\n")
                with self.editor_then(out, parked, unreadable=True, sigint=False):
                    code, err = self.cli_again_code(out, parked)
                self.assertEqual(code, 2, err)
                self.assertEqual(out.read_bytes(), b"EDITOR\n", "neither restored over nor removed")
                self.assertEqual(parked.read_bytes(), b"OLD-P\n")
                self.assertIn("UNVERIFIED (cannot be read back) %s" % out, err)
                self.assertNotIn("no output file was changed", err)

    def test_r7_pass10_a2_a_held_sigint_does_not_claim_a_restore_another_writer_s_file_prevented(self) -> None:
        """r7 pass 10 A2: the rollback skipped a file holding another writer's bytes without counting it, so the run said 'no output file
        was changed' and, under a held Ctrl+C, 'every output was written in full or restored' while EDITOR\\n stayed in the main file."""
        root = self.tmp_root()
        out, parked = root / "roadmap.md", root / "roadmap-parked.md"
        out.write_bytes(b"OLD-M\n")
        parked.write_bytes(b"OLD-P\n")
        err = io.StringIO()
        with self.editor_then(out, parked, unreadable=False, sigint=True), contextlib.redirect_stderr(err), \
                self.assertRaises(KeyboardInterrupt):
            render_roadmap.main(["--card-queue", str(root / "q.json"), "--out", str(out), "--parked-out", str(parked)])
        self.assertEqual(out.read_bytes(), b"EDITOR\n")
        self.assertIn("left as another writer wrote them (not restored): %s" % out, err.getvalue())
        self.assertNotIn("no output file was changed", err.getvalue())
        self.assertIn("not every output is confirmed", err.getvalue())
        self.assertNotIn("every output was written in full or restored", err.getvalue())

    def test_r7_pass10_a3_two_absent_names_that_differ_only_in_case_are_refused(self) -> None:
        """r7 pass 10 A3: with the output absent in a case-insensitive folder, --out Roadmap.md --parked-out roadmap.md --check returned 1
        (two missing files) instead of refusing one file named twice. Neither name exists, so nothing read-only tells a case-sensitive
        folder from a case-insensitive one: such a pair is refused (no roadmap pair needs two names that differ only in case). When either
        exists, realpath and samefile decide (test_r7_pass9_a1_sibling_identity_does_not_fold_case)."""
        if os.name != "nt":
            self.skipTest("the fold is the Windows default; os.path.normcase folds nothing elsewhere")
        root = self.tmp_root()
        for extra in (("--check",), ()):
            with self.subTest(extra=extra):
                code, err = self.cli_again_code(root / "Roadmap.md", root / "roadmap.md", *extra)
                self.assertEqual(code, 2, err)
                self.assertIn("--parked-out must name a different file than --out", err)
                self.assertEqual(sorted(p.name for p in root.iterdir()), ["q.json"])

    def test_r7_pass10_a4_a_companion_whose_metadata_cannot_be_read_is_not_skipped(self) -> None:
        """r7 pass 10 A4: a bare --out whose main holds no pointer probes <stem>-parked<suffix>; a metadata probe that raised
        PermissionError escaped main() on Python 3.12 and read as 'absent' on 3.14, so --check confirmed the main file alone (exit 0).
        Unreadable is neither absent nor present: --check keeps status 1 and says it cannot be read; a write refuses (exit 2)."""
        root = self.tmp_root()
        out = root / "review-main.md"
        companion = root / "review-main-parked.md"
        code, err = self.bare(out)
        self.assertEqual(code, 0, err)
        companion.write_bytes(b"OLD-P\n")
        before = out.read_bytes()
        real_stat, real_is_file = os.stat, Path.is_file

        def stat_(path, *args, **kwargs):
            if os.fspath(path) == str(companion):
                raise PermissionError(13, "denied (test)", str(companion))
            return real_stat(path, *args, **kwargs)

        def is_file(python):   # Path.is_file on a metadata probe that is refused: 3.12 raises, 3.14 reads it as absent
            def probe(self_path, *args, **kwargs):
                if str(self_path) == str(companion):
                    if python == "3.12":
                        raise PermissionError(13, "denied (test)", str(companion))
                    return False
                return real_is_file(self_path, *args, **kwargs)
            return probe
        for python in ("3.12", "3.14"):
            for extra, expected in ((("--check",), 1), ((), 2)):
                with self.subTest(python=python, extra=extra):
                    with mock.patch.object(render_roadmap.os, "stat", stat_), mock.patch.object(Path, "is_file", is_file(python)):
                        try:
                            code, err = self.bare(out, *extra)
                        except PermissionError as exc:   # escaped main(): the 3.12 shape before the fix
                            code, err = "escaped", str(exc)
                    self.assertEqual(code, expected, err)
                    self.assertIn("cannot be read", err)
                    self.assertEqual((out.read_bytes(), companion.read_bytes()), (before, b"OLD-P\n"))

    def test_r7_pass10_a5_name_rules_read_the_lexically_reduced_name(self) -> None:
        """r7 pass 10 A5: Win32 reduces 'docs\\discard:unused\\..\\roadmap.md' to docs\\roadmap.md, but the ':' and control-character
        rule read the cancelled segment and refused the tracked pair (exit 2). Like the reserved-name rule (r6 pass 9 A4), it reads the
        reduced name; the resolved name is still checked as well."""
        if os.name != "nt":
            self.skipTest("POSIX resolves '..' through the folder, not lexically")
        code, out, parked, err = self.run_main(self.board(150))
        self.assertEqual(code, 0, err)
        root = out.parent
        for segment in ("discard:unused", "discard\x01"):
            for flag in ("--out", "--parked-out"):
                with self.subTest(segment=segment, flag=flag):
                    spelled_out = root / segment / ".." / out.name if flag == "--out" else out
                    spelled_parked = root / segment / ".." / parked.name if flag == "--parked-out" else parked
                    code, err = self.cli_again_code(Path(str(spelled_out)), Path(str(spelled_parked)), "--check")
                    self.assertEqual(code, 0, err)
        self.assertIn("must name a plain file", self.cli_again_code(root / "ab:c.md", parked, "--check")[1], "a surviving ':' still refuses")

    def test_r3_advisory_a12_a_boolean_priority_is_refused(self) -> None:
        root = self.tmp_root()
        (root / "q.json").write_text(json.dumps(dict(self.EMPTY, rows=[row("OPEN-A", "queued", "2026-09-01", priority=True)])),
                                     encoding="utf-8")
        self.assertIn("non-integer priority", self.refused(root, "--out", str(root / "roadmap.md")))

    def test_r8_pass11_a1_the_queue_file_this_run_read_is_never_written_after_a_publisher_swaps_the_name(self) -> None:
        """r7 pass 11 A1: --card-queue queue.json names snapshot A when the run loads it; a publisher then points queue.json at snapshot B.
        The identity checks protected B (what the name reached after the load), so --parked-out snapshot-a.json (or --out) replaced the
        snapshot the run had read with rendered Markdown (exit 0). The file whose bytes were read is protected by its own identity, taken
        from the open handle, and the queue name is resolved before the load, so the protected file is the one read."""
        for flag in ("--parked-out", "--out"):
            with self.subTest(flag=flag):
                root = self.tmp_root()
                snap_a, snap_b, queue = root / "snapshot-a.json", root / "snapshot-b.json", root / "queue.json"
                snap_a.write_text(json.dumps(self.EMPTY), encoding="utf-8")
                snap_b.write_text(json.dumps(self.EMPTY), encoding="utf-8")
                os.link(snap_a, queue)   # queue.json reaches snapshot A (a hard link: no symlink privilege needed)
                before = snap_a.read_bytes()
                real_load = render_roadmap._load

                def load(path, *args, **kwargs):
                    data = real_load(path, *args, **kwargs)
                    os.link(snap_b, root / "publish.tmp")   # the publisher swaps queue.json to snapshot B after the load
                    os.replace(root / "publish.tmp", queue)
                    return data
                out, parked = (root / "roadmap.md", snap_a) if flag == "--parked-out" else (snap_a, root / "roadmap-parked.md")
                err = io.StringIO()
                with mock.patch.object(render_roadmap, "_load", load), contextlib.redirect_stderr(err):
                    try:
                        code = render_roadmap.main(["--card-queue", str(queue), "--out", str(out), "--parked-out", str(parked)])
                    except SystemExit as exc:
                        code = exc.code
                self.assertEqual(code, 2, err.getvalue())
                self.assertEqual(snap_a.read_bytes(), before, "the snapshot this run read keeps its bytes")
                self.assertIn("--card-queue", err.getvalue())

    def rotate_into_junction(self, stage: Path, incoming: Path, state: dict) -> None:
        """A publisher's folder rotation: stage is renamed away and a junction named stage now reaches incoming. A refusal (the run holds
        the folder) is recorded, not raised: the renderer is under test, not the rotation."""
        import _winapi
        try:
            os.rename(stage, stage.with_name(stage.name + "-old"))
        except OSError as exc:
            state["blocked"] = str(exc)
            return
        _winapi.CreateJunction(str(incoming), str(stage))
        self.addCleanup(lambda: os.path.lexists(stage) and os.rmdir(stage))
        state["rotated"] = True

    def test_r8_pass11_a2_a_folder_rotated_into_a_junction_never_redirects_a_write(self) -> None:
        """r7 pass 11 A2: --parked-out stage\\roadmap-parked.md; after the checks (before the writes, or after the main write) stage is
        renamed away and replaced by a junction to incoming. _put wrote the same spelling through the new parent, replacing incoming's
        roadmap-parked.md (OTHER), and the read-back followed it too (exit 0). The run now holds every output folder open without delete
        sharing for the whole write, after checking it is still the folder the checks saw: a rotation before the hold is refused (exit 2,
        nothing written), and one during it is refused by Windows."""
        if os.name != "nt":
            self.skipTest("junctions and the folder hold are Windows behaviour")
        for when in ("before the writes", "after the main write"):
            with self.subTest(when=when):
                root = self.tmp_root()
                stage, incoming = root / "stage", root / "incoming"
                stage.mkdir()
                incoming.mkdir()
                out, parked = root / "roadmap.md", stage / "roadmap-parked.md"
                parked.write_bytes(b"OLD PARKED\n")
                (incoming / "roadmap-parked.md").write_bytes(b"OTHER\n")
                state = {}
                real_put, real_write_all = render_roadmap._put, render_roadmap._write_all

                def put(target, data, *expect):
                    real_put(target, data, *expect)
                    if when == "after the main write" and Path(target).name == "roadmap.md" and not state:
                        self.rotate_into_junction(stage, incoming, state)

                def write_all(*args, **kwargs):
                    if when == "before the writes":
                        self.rotate_into_junction(stage, incoming, state)
                    return real_write_all(*args, **kwargs)
                err = io.StringIO()
                with mock.patch.object(render_roadmap, "_put", put), mock.patch.object(render_roadmap, "_write_all", write_all), \
                        contextlib.redirect_stderr(err):
                    try:
                        code = render_roadmap.main(["--card-queue", str(root / "q.json"), "--out", str(out), "--parked-out", str(parked)])
                    except SystemExit as exc:
                        code = exc.code
                self.assertEqual((incoming / "roadmap-parked.md").read_bytes(), b"OTHER\n", "incoming's file is never written")
                if state.get("rotated"):
                    self.assertEqual(code, 2, err.getvalue())
                    self.assertIn("changed since the check", err.getvalue())
                else:
                    self.assertIn("blocked", state)
                    self.assertEqual(code, 0, err.getvalue())
                    self.assertTrue(parked.read_bytes().startswith(b"# MLV-App parked product cards"))

    def test_r8_pass11_a3_an_output_that_vanishes_during_the_target_probe_is_missing_under_check(self) -> None:
        """r7 pass 11 A3: _target_problem probed lexists, then isfile; an output removed between the two read as 'not a regular file' and
        --check exited 2 where a missing output is comparison status 1. One metadata probe classifies it: absent is missing (status 1),
        a probe that is refused is 'cannot be read' (status 1 under --check, exit 2 for a write)."""
        for which in ("out", "parked"):
            with self.subTest(which=which):
                root = self.tmp_root()
                out, parked = root / "review-main.md", root / "review-parked.md"
                self.assertEqual(self.cli_again_code(out, parked)[0], 0)
                target = out if which == "out" else parked
                real_resolve, real_stat, real_isfile = render_roadmap._resolve, os.stat, os.path.isfile
                trap = {"armed": False}

                def resolve(path):
                    resolved = real_resolve(path)
                    if resolved == target:
                        trap["armed"] = True   # the next metadata probe of the output is the target check
                    return resolved

                def vanishing(real):
                    def probe(path, *args, **kwargs):
                        if trap["armed"] and os.fspath(path) == str(target):
                            trap["armed"] = False
                            os.unlink(target)   # another process removes it between the probes
                        return real(path, *args, **kwargs)
                    return probe
                with mock.patch.object(render_roadmap, "_resolve", resolve), mock.patch.object(os, "stat", vanishing(real_stat)), \
                        mock.patch.object(os.path, "isfile", vanishing(real_isfile)):
                    code, err = self.cli_again_code(out, parked, "--check")
                self.assertFalse(target.exists())
                self.assertEqual(code, 1, err)
                self.assertIn("%s is missing" % target, err)
        root = self.tmp_root()
        out, parked = root / "review-main.md", root / "review-parked.md"
        self.assertEqual(self.cli_again_code(out, parked)[0], 0)
        real_stat = os.stat

        def denied(path, *args, **kwargs):
            if os.fspath(path) == str(parked):
                raise PermissionError(13, "denied (test)", str(parked))
            return real_stat(path, *args, **kwargs)
        for extra, expected in ((("--check",), 1), ((), 2)):
            with self.subTest(refused_probe=extra):
                with mock.patch.object(os, "stat", denied):
                    code, err = self.cli_again_code(out, parked, *extra)
                self.assertEqual(code, expected, err)
                self.assertIn("cannot be read", err)

    def test_r8_pass11_a4_the_main_file_changes_only_where_the_single_file_tier_changes(self) -> None:
        """r7 pass 11 A4: 25 open owner asks of kind q and 115 old parks fit the base tier; a 116th old park (outside the drain window)
        pushes the single file to the collapsed fallback and the main file goes from 1885 to 2026 CRLF bytes. That is the documented
        design (r2 A1: the main file is the single file's text above the parked heading, so the hub's drift detector and the tracked file
        read one open table), and the claim that the main file 'does not grow with the parked backlog' was wrong: it changes exactly where
        render()'s tier does, stays within budget (or the pair is refused), and is constant past the last tier. Pinned on the adversary's
        board, swept across the boundary."""
        stamp = "2026-10-01"

        def board(parks: int) -> dict:
            rows = [row("ASK-%02d" % i, "queued", stamp, kind="q", priority=1, origin="owner") for i in range(25)]
            rows += [row("PARK-%03d" % i, "parked", stamp, priority=1, notes="x" * 140) for i in range(parks)]
            return {"schema": "mlv-app/card-queue/v1", "generated_utc": "2026-12-16T14:00:00Z", "rows": rows}

        def strip(text: str) -> str:
            return re.sub(r"sha256 [0-9a-f]{64}", "sha256 <digest>", text)
        mains, heads = {}, {}
        for n in range(100, 181):
            data = board(n)
            main_text = render_roadmap.render_split(data)[0]
            self.assertLessEqual(render_roadmap._budget_size(main_text), ROADMAP_BUDGET_BYTES)
            heads[n] = render_roadmap._split_at_parked(render_roadmap.render(data))[0]
            self.assertTrue(main_text.startswith(heads[n]), "the main file is the single file's text above the parked heading")
            mains[n] = strip(main_text)
        changes = [n for n in range(101, 181) if mains[n] != mains[n - 1]]
        self.assertEqual(changes, [n for n in range(101, 181) if heads[n] != heads[n - 1]], "it changes only where the tier does")
        # owner caps 22..1 (106-113), the collapsed tier (114), the base tier (115), the collapsed fallback from 116 (the adversary's step)
        self.assertEqual(changes, list(range(106, 117)))
        self.assertEqual(len(set(mains[n] for n in range(116, 181))), 1, "constant past the last tier")
        self.assertEqual((render_roadmap._budget_size(render_roadmap.render_split(board(115))[0]),
                          render_roadmap._budget_size(render_roadmap.render_split(board(116))[0])), (1885, 2026))
        self.assertNotIn("does not grow with the parked backlog", render_roadmap.__doc__)

    def test_r8_pass12_a1_a_folder_rotated_between_the_two_output_checks_is_refused(self) -> None:
        """r8 pass 12 A1: --out stage\\roadmap.md --parked-out stage\\roadmap-parked.md; stage is replaced by another folder between the two
        checked() calls. The second capture overwrote the first folder identity, so the hold accepted the new folder and both writes could
        land there. The first identity a folder shows is kept, and a later check that sees another one refuses (exit 2)."""
        root = self.tmp_root()
        stage = root / "stage"
        stage.mkdir()
        out, parked = stage / "roadmap.md", stage / "roadmap-parked.md"
        out.write_bytes(b"OLD-M\n")
        parked.write_bytes(b"OLD-P\n")
        real_resolve, calls, state = render_roadmap._resolve, [], {}

        def resolve(path):
            calls.append(path)
            if Path(path) == parked:   # the --parked-out check: the publisher has replaced stage with a new folder holding both names
                try:
                    os.rename(stage, root / "stage-old")
                except OSError as exc:   # (r9 pass 14 A3) the hold on --out's folder, taken before this check, refuses it (Windows)
                    state["refused"] = exc
                    raise
                stage.mkdir()
                out.write_bytes(b"NEW-M\n")
                parked.write_bytes(b"NEW-P\n")
            return real_resolve(path)
        err = io.StringIO()
        with mock.patch.object(render_roadmap, "_resolve", resolve), contextlib.redirect_stderr(err):
            try:
                code = render_roadmap.main(["--card-queue", str(root / "q.json"), "--out", str(out), "--parked-out", str(parked)])
            except SystemExit as exc:
                code = exc.code
        self.assertEqual(code, 2, err.getvalue())
        if "refused" in state:   # the rotation never happened: no file in stage changed
            self.assertEqual((out.read_bytes(), parked.read_bytes()), (b"OLD-M\n", b"OLD-P\n"))
            self.assertFalse((root / "stage-old").exists())
            return
        self.assertEqual((out.read_bytes(), parked.read_bytes()), (b"NEW-M\n", b"NEW-P\n"), "the new folder's files are not written")
        self.assertEqual(((root / "stage-old" / "roadmap.md").read_bytes(), (root / "stage-old" / "roadmap-parked.md").read_bytes()),
                         (b"OLD-M\n", b"OLD-P\n"))
        self.assertIn("changed", err.getvalue())

    def test_r8_pass12_a2_the_file_the_queue_name_reaches_after_the_load_is_never_written(self) -> None:
        """r8 pass 12 A2: queue.json reaches snapshot A at the load and snapshot B after it; --parked-out snapshot-b.json (or --out). r8's
        A1 fix protected only A (resolved before the load), so B was replaced and the queue NAME then read rendered Markdown. Both are
        protected: the file read (by identity) and whatever the --card-queue name reaches, re-checked before each write."""
        for flag in ("--parked-out", "--out"):
            for when in ("after the load", "after the checks"):
                with self.subTest(flag=flag, when=when):
                    root = self.tmp_root()
                    snap_a, snap_b, queue = root / "snapshot-a.json", root / "snapshot-b.json", root / "queue.json"
                    snap_a.write_text(json.dumps(self.EMPTY), encoding="utf-8")
                    snap_b.write_text(json.dumps(self.EMPTY), encoding="utf-8")
                    os.link(snap_a, queue)
                    before = snap_b.read_bytes()
                    real_resolve, first = render_roadmap._resolve, {"queue": True}

                    def resolve(path):   # a symbolic link queue.json -> snapshot-a.json at the load (no symlink privilege needed)
                        if Path(path) == queue and first["queue"]:
                            first["queue"] = False
                            return real_resolve(snap_a)
                        return real_resolve(path)

                    def publish():
                        os.link(snap_b, root / "publish.tmp")
                        os.replace(root / "publish.tmp", queue)
                    real_load, real_write_all = render_roadmap._load, render_roadmap._write_all

                    def load(path, *args, **kwargs):
                        data = real_load(path, *args, **kwargs)
                        if when == "after the load":
                            publish()
                        return data

                    def write_all(*args, **kwargs):
                        if when == "after the checks":
                            publish()
                        return real_write_all(*args, **kwargs)
                    out, parked = (root / "roadmap.md", snap_b) if flag == "--parked-out" else (snap_b, root / "roadmap-parked.md")
                    err = io.StringIO()
                    with mock.patch.object(render_roadmap, "_load", load), mock.patch.object(render_roadmap, "_write_all", write_all), \
                            mock.patch.object(render_roadmap, "_resolve", resolve), contextlib.redirect_stderr(err):
                        try:
                            code = render_roadmap.main(["--card-queue", str(queue), "--out", str(out), "--parked-out", str(parked)])
                        except SystemExit as exc:
                            code = exc.code
                    self.assertEqual(code, 2, err.getvalue())
                    self.assertEqual(snap_b.read_bytes(), before, "the file the queue name reaches keeps its bytes")
                    self.assertEqual(queue.read_bytes(), before)

    def test_r8_pass12_a3_a_folder_the_hold_cannot_open_is_still_written_and_checked(self) -> None:
        """r8 pass 12 A3: a POSIX folder of mode 0300 (write and search, no list) holds a usable output, but the hold's read-open of the
        folder needed list access, so the write exited 2 and a current --check exited 1. A folder the hold cannot open is checked by its
        identity alone (not held), and the write and --check go on. (r8 pass 12 A5) An absent folder is not a hold failure either: its
        output is reported missing."""
        root = self.tmp_root()
        out, parked = root / "roadmap.md", root / "roadmap-parked.md"
        self.assertEqual(self.cli_again_code(out, parked)[0], 0)

        def refused(folder):
            raise PermissionError(13, "denied (test)", folder)
        for extra in ((), ("--check",)):
            with self.subTest(extra=extra):
                with mock.patch.object(render_roadmap, "_open_folder", refused):
                    code, err = self.cli_again_code(out, parked, *extra)
                self.assertEqual(code, 0, err)
        if os.name != "nt" and hasattr(os, "geteuid") and os.geteuid() != 0:
            listless = root / "listless"
            listless.mkdir()
            out2, parked2 = listless / "roadmap.md", listless / "roadmap-parked.md"
            self.assertEqual(self.cli_again_code(out2, parked2)[0], 0)
            os.chmod(listless, 0o300)
            self.addCleanup(os.chmod, listless, 0o700)
            for extra in ((), ("--check",)):
                with self.subTest(posix_mode="0300", extra=extra):
                    code, err = self.cli_again_code(out2, parked2, *extra)
                    self.assertEqual(code, 0, err)
        absent = root / "absent-folder" / "roadmap.md"
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            code = render_roadmap.main(["--card-queue", str(root / "q.json"), "--out", str(absent), "--parked-out", str(parked), "--check"])
        err = err.getvalue()
        self.assertEqual(code, 1, err)
        self.assertIn("%s is missing" % absent, err)
        self.assertNotIn("could not hold", err)

    def test_r9_pass13_a1_a_default_companion_name_too_long_for_the_file_system_is_no_companion(self) -> None:
        """r8 pass 13 A1: a bare --out whose stem is 249 characters derives <stem>-parked.md, a 259-character name no file system holds.
        Its probe raised WinError 123 (ENAMETOOLONG on POSIX), so a valid single-file write exited 2 and a current --check exited 1.
        An invalid-name answer from that probe means no companion can exist there: the single-file workflow goes on. Also driven by a
        seam for each code a file system gives for a name it cannot hold (123, 206 on Windows; ENAMETOOLONG)."""
        root = self.tmp_root()
        out = root / ("a" * 249 + ".md")
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            code = render_roadmap.main(["--card-queue", str(root / "q.json"), "--out", str(out)])
        self.assertEqual(code, 0, err.getvalue())
        with contextlib.redirect_stderr(err):
            code = render_roadmap.main(["--card-queue", str(root / "q.json"), "--out", str(out), "--check"])
        self.assertEqual(code, 0, err.getvalue())
        out2 = root / "roadmap.md"
        companion = str(root / "roadmap-parked.md")
        real_stat = os.stat
        for winerror, number in ((123, errno.EINVAL), (206, errno.ENAMETOOLONG), (None, errno.ENAMETOOLONG)):
            def too_long(path, *args, **kwargs):
                if os.fspath(path) == companion:
                    exc = OSError(number, "name too long (test)", companion)
                    if winerror is not None:
                        exc.winerror = winerror
                    raise exc
                return real_stat(path, *args, **kwargs)
            for extra in ((), ("--check",)):
                with self.subTest(winerror=winerror, errno=number, extra=extra):
                    err = io.StringIO()
                    with mock.patch.object(os, "stat", too_long), contextlib.redirect_stderr(err):
                        try:
                            code = render_roadmap.main(["--card-queue", str(root / "q.json"), "--out", str(out2), *extra])
                        except SystemExit as exc:
                            code = exc.code
                    self.assertEqual(code, 0, err.getvalue())

    def test_r9_pass13_a2_a_queue_name_switched_to_the_output_during_the_write_is_restored(self) -> None:
        """r8 pass 13 A2: queue.json reaches snapshot-a at the load; the publisher points it at snapshot-b (the output) while _put fsyncs,
        after the last pre-write check. os.replace then installed rendered Markdown where the queue name reads. Each write is checked
        again after its replace: a file the queue name now reaches is this run's to undo, so the run restores the snapshot's bytes and
        exits 2. The queue name is a symbolic link here, modelled by os.path.samefile (no symlink privilege needed)."""
        for flag in ("--out", "--parked-out"):
            with self.subTest(flag=flag):
                root = self.tmp_root()
                snap_a, snap_b, queue = root / "snapshot-a.json", root / "snapshot-b.json", root / "queue.json"
                snap_a.write_text(json.dumps(self.EMPTY), encoding="utf-8")
                snap_b.write_text(json.dumps(dict(self.EMPTY, generated_utc="2026-12-16T14:01:00Z")), encoding="utf-8")
                queue.write_bytes(snap_a.read_bytes())
                before = snap_b.read_bytes()
                state = {"published": False, "fsyncs": 0}
                out, parked = (snap_b, root / "roadmap-parked.md") if flag == "--out" else (root / "roadmap.md", snap_b)
                publish_at = 1 if flag == "--out" else 2
                real_samefile, real_fsync, real_resolve = os.path.samefile, os.fsync, render_roadmap._resolve

                def reach(path):
                    return (snap_b if state["published"] else snap_a) if Path(os.fspath(path)) == queue else path

                def samefile(a, b):
                    return real_samefile(reach(a), reach(b))

                def resolve(path):
                    return real_resolve(reach(path))

                def fsync(fd):
                    state["fsyncs"] += 1
                    real_fsync(fd)
                    if state["fsyncs"] == publish_at:
                        state["published"] = True
                err = io.StringIO()
                with mock.patch.object(os.path, "samefile", samefile), mock.patch.object(os, "fsync", fsync), \
                        mock.patch.object(render_roadmap, "_resolve", resolve), contextlib.redirect_stderr(err):
                    try:
                        code = render_roadmap.main(["--card-queue", str(queue), "--out", str(out), "--parked-out", str(parked)])
                    except SystemExit as exc:
                        code = exc.code
                self.assertTrue(state["published"])
                self.assertEqual(code, 2, err.getvalue())
                self.assertEqual(snap_b.read_bytes(), before, "the file the queue name reaches holds the snapshot again")

    def test_r9_pass13_a3_a_folder_rotated_after_the_output_probe_is_refused(self) -> None:
        """r8 pass 13 A3: --out stage\\roadmap.md --parked-out parked\\parked.md. stage is rotated after the output's probe and before its
        identity was sampled, so the replacement was recorded as the folder the checks saw and the hold accepted it. The identity is
        sampled before the probe and compared after it: a rotation in between refuses (exit 2) and no file in either folder changes."""
        root = self.tmp_root()
        stage, other = root / "stage", root / "parked"
        stage.mkdir()
        other.mkdir()
        out, parked = stage / "roadmap.md", other / "parked.md"
        out.write_bytes(b"OLD-M\n")
        parked.write_bytes(b"OLD-P\n")
        real_problem, done = render_roadmap._target_problem, {"rotated": False}

        def problem(resolved):
            answer = real_problem(resolved)
            if Path(resolved) == out and not done["rotated"]:
                done["rotated"] = True
                os.rename(stage, root / "stage-old")
                stage.mkdir()
                out.write_bytes(b"NEW-M\n")
            return answer
        err = io.StringIO()
        with mock.patch.object(render_roadmap, "_target_problem", problem), contextlib.redirect_stderr(err):
            try:
                code = render_roadmap.main(["--card-queue", str(root / "q.json"), "--out", str(out), "--parked-out", str(parked)])
            except SystemExit as exc:
                code = exc.code
        self.assertTrue(done["rotated"])
        self.assertEqual(code, 2, err.getvalue())
        self.assertEqual(out.read_bytes(), b"NEW-M\n")
        self.assertEqual((root / "stage-old" / "roadmap.md").read_bytes(), b"OLD-M\n")
        self.assertEqual(parked.read_bytes(), b"OLD-P\n")
        self.assertIn("changed", err.getvalue())

    def test_r9_pass13_a4_an_absent_output_folder_that_appears_during_the_write_gets_no_file(self) -> None:
        """r8 pass 13 A4: --out pending\\roadmap.md --parked-out docs\\roadmap-parked.md with pending absent. pending was made after the
        last still() and before mkstemp, so the main file was installed there and the companion replaced; the final folder check then
        exited outside the rollback, leaving both. A write refuses an absent output folder up front (mkstemp could not write there), and
        the post-write folder and queue checks run inside the rollback. Both inputs: the folder made at the first mkstemp, and made after
        both writes (before the read-back)."""
        for when in ("mkstemp", "read-back"):
            with self.subTest(when=when):
                root = self.tmp_root()
                pending, docs = root / "pending", root / "docs"
                docs.mkdir()
                out, parked = pending / "roadmap.md", docs / "roadmap-parked.md"
                parked.write_bytes(b"OLD-P\n")
                real_mkstemp, real_compare = tempfile.mkstemp, render_roadmap._compare

                def mkstemp(*args, **kwargs):
                    if when == "mkstemp" and not pending.exists():
                        pending.mkdir()
                    return real_mkstemp(*args, **kwargs)

                def compare(target, before):
                    if when == "read-back" and not pending.exists():
                        pending.mkdir()
                    return real_compare(target, before)
                err = io.StringIO()
                with mock.patch.object(tempfile, "mkstemp", mkstemp), mock.patch.object(render_roadmap, "_compare", compare), \
                        contextlib.redirect_stderr(err):
                    try:
                        code = render_roadmap.main(["--card-queue", str(root / "q.json"), "--out", str(out), "--parked-out", str(parked)])
                    except SystemExit as exc:
                        code = exc.code
                self.assertEqual(code, 2, err.getvalue())
                self.assertFalse(out.exists(), "no file is installed in a folder that was absent at the checks")
                self.assertEqual(parked.read_bytes(), b"OLD-P\n", "the companion keeps its bytes")
                self.assertIn("no output file was changed", err.getvalue())

    def test_r9_pass13_a5_a_temp_name_the_path_limit_refuses_falls_back_to_a_shorter_one(self) -> None:
        """r8 pass 13 A5: _put's temp name (.render_roadmap-XXXXXXXX.tmp, 28 bytes) can exceed the system path limit where the output's
        own name does not, so a valid long-path write exited 2. On ENAMETOOLONG (WinError 206) the temp is made again with the shortest
        name mkstemp makes ('.' and 8 random characters, 9 bytes). Swept over file systems whose path limit is the output path plus 0..30
        bytes: every limit at which the 9-byte name fits writes (exit 0); the documented limit is an output folder path within 10 bytes
        of the system limit with an output name shorter than 9 bytes."""
        root = self.tmp_root()
        out = root / "roadmap.md"   # a 10-byte name: the 9-byte fallback always fits within the output path's own length
        real_mkstemp = tempfile.mkstemp
        for slack in range(0, 31):
            limit = len(str(out)) + slack

            def mkstemp(suffix=None, prefix=None, dir=None, text=False):
                if len(os.path.join(dir, (prefix or "") + "x" * 8 + (suffix or ""))) > limit:
                    exc = OSError(errno.ENAMETOOLONG, "path too long (test)")
                    if os.name == "nt":
                        exc.winerror = 206
                    raise exc
                return real_mkstemp(suffix=suffix, prefix=prefix, dir=dir, text=text)
            with self.subTest(slack=slack):
                if out.exists():
                    out.unlink()
                err = io.StringIO()
                with mock.patch.object(tempfile, "mkstemp", mkstemp), contextlib.redirect_stderr(err):
                    try:
                        code = render_roadmap.main(["--card-queue", str(root / "q.json"), "--out", str(out)])
                    except SystemExit as exc:
                        code = exc.code
                self.assertEqual(code, 0, err.getvalue())
                self.assertEqual(out.read_bytes().decode("utf-8"), render_roadmap.render(self.EMPTY))
                self.assertEqual(sorted(p.name for p in root.iterdir()), ["q.json", "roadmap.md"], "no temp file is left")

    def test_r9_pass14_a1_a_snapshot_published_at_the_output_during_the_write_is_kept(self) -> None:
        """r9 pass 14 A1: --card-queue queue.json --out b.json; during the temp's fsync the publisher writes a snapshot at b.json and
        points queue.json at it. os.replace discarded that snapshot, and the rollback then removed the rendered file (b.json absent at the
        backup) or restored the OLDER snapshot read before the write, reporting no file changed. An absent output is installed without
        replacing (a file made meanwhile refuses the install), and an existing one only over the bytes the backup read: the publisher's
        snapshot is kept in both cases, and the run exits 2 naming it."""
        for case in ("absent at the backup", "older snapshot at the backup"):
            with self.subTest(case=case):
                root = self.tmp_root()
                snap_a, snap_b, queue = root / "a.json", root / "b.json", root / "queue.json"
                snap_a.write_text(json.dumps(self.EMPTY), encoding="utf-8")
                queue.write_bytes(snap_a.read_bytes())
                published = json.dumps(dict(self.EMPTY, generated_utc="2026-12-16T15:10:00Z")).encode("utf-8")
                if case == "older snapshot at the backup":
                    snap_b.write_text(json.dumps(dict(self.EMPTY, generated_utc="2026-12-16T15:00:00Z")), encoding="utf-8")
                state = {"published": False}
                real_samefile, real_fsync, real_resolve = os.path.samefile, os.fsync, render_roadmap._resolve

                def reach(path):
                    return (snap_b if state["published"] else snap_a) if Path(os.fspath(path)) == queue else path

                def samefile(a, b):
                    return real_samefile(reach(a), reach(b))

                def resolve(path):
                    return real_resolve(reach(path))

                def fsync(fd):
                    real_fsync(fd)
                    if not state["published"]:
                        snap_b.write_bytes(published)   # the publisher's new snapshot, then the switch of the queue name
                        state["published"] = True
                err = io.StringIO()
                with mock.patch.object(os.path, "samefile", samefile), mock.patch.object(os, "fsync", fsync), \
                        mock.patch.object(render_roadmap, "_resolve", resolve), contextlib.redirect_stderr(err):
                    try:
                        code = render_roadmap.main(["--card-queue", str(queue), "--out", str(snap_b)])
                    except SystemExit as exc:
                        code = exc.code
                self.assertTrue(state["published"])
                self.assertEqual(code, 2, err.getvalue())
                self.assertEqual(snap_b.read_bytes(), published, "the publisher's snapshot is kept")
                self.assertNotIn("no output file was changed", err.getvalue())
                self.assertIn("another writer", err.getvalue())
                self.assertEqual(sorted(p.name for p in root.iterdir()), ["a.json", "b.json", "q.json", "queue.json"], "no temp left")

    def test_r9_pass14_a2_an_output_folder_absent_at_the_checks_and_made_before_the_hold_gets_no_file(self) -> None:
        """r9 pass 14 A2: --out pending\\roadmap.md --parked-out docs\\roadmap-parked.md, pending absent at both folder samples and made
        after checked() returns and before the hold opens it. The checks recorded None (also the value for an identity that cannot be
        read), so the hold took the new folder and both writes landed. Absent is recorded as absent: a folder there at the hold refuses."""
        for when in ("first hold open", "second hold open"):
            with self.subTest(when=when):
                root = self.tmp_root()
                pending, docs = root / "pending", root / "docs"
                docs.mkdir()
                out, parked = pending / "roadmap.md", docs / "roadmap-parked.md"
                parked.write_bytes(b"OLD-P\n")
                real_open, opens = render_roadmap._open_folder, []

                def open_folder(folder):
                    opens.append(folder)
                    if Path(folder) == pending and not pending.exists() and (when == "first hold open" or len(opens) > 1):
                        pending.mkdir()
                    return real_open(folder)
                argv = ["--card-queue", str(root / "q.json"), "--out", str(out), "--parked-out", str(parked)]
                if when == "second hold open":   # pending is the --parked-out folder, opened after docs
                    argv = ["--card-queue", str(root / "q.json"), "--out", str(docs / "roadmap.md"), "--parked-out", str(out)]
                err = io.StringIO()
                with mock.patch.object(render_roadmap, "_open_folder", open_folder), contextlib.redirect_stderr(err):
                    try:
                        code = render_roadmap.main(argv)
                    except SystemExit as exc:
                        code = exc.code
                self.assertTrue(pending.exists())
                self.assertEqual(code, 2, err.getvalue())
                self.assertFalse(out.exists(), "no file is installed in a folder that was absent at the checks")
                self.assertEqual(parked.read_bytes(), b"OLD-P\n")
                self.assertFalse((docs / "roadmap.md").exists())
                self.assertIn("no output file was changed", err.getvalue())

    def test_r9_pass14_a3_the_pointer_is_read_from_the_checked_folder(self) -> None:
        """r9 pass 14 A3: a bare --out stage\\roadmap.md whose main points at ../archive/a.md. After the folder samples, stage is moved
        aside for the pointer read and a folder whose main points at ../archive/b.md is put there, then the original comes back before the
        hold. The run chose archive/b.md and rewrote it. The hold on --out's folder is taken before the pointer is read: on Windows the
        rotation is refused, on POSIX the read goes through the held folder. Either way archive/b.md keeps its bytes and the pair written
        is stage/roadmap.md + archive/a.md."""
        root = self.tmp_root()
        stage, swap, archive = root / "stage", root / "swap", root / "archive"
        for folder in (stage, swap, archive):
            folder.mkdir()
        q = str(root / "q.json")
        for main_file, parked_file in ((stage / "roadmap.md", archive / "a.md"), (swap / "roadmap.md", archive / "b.md")):
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(render_roadmap.main(["--card-queue", q, "--out", str(main_file), "--parked-out", str(parked_file)]), 0)
        (archive / "b.md").write_bytes(b"B-STAYS\n")
        (archive / "a.md").write_bytes(b"A-OLD\n")
        real_pointed, done = render_roadmap._pointed_companion, {}

        def pointed(*args, **kwargs):
            try:
                os.rename(stage, root / "stage-aside")
                os.rename(swap, stage)
            except OSError as exc:   # the hold refused the rotation (Windows)
                done["refused"] = exc
                return real_pointed(*args, **kwargs)
            try:
                return real_pointed(*args, **kwargs)
            finally:
                os.rename(stage, swap)
                os.rename(root / "stage-aside", stage)
                done["rotated"] = True
        err = io.StringIO()
        with mock.patch.object(render_roadmap, "_pointed_companion", pointed), contextlib.redirect_stderr(err):
            try:
                code = render_roadmap.main(["--card-queue", q, "--out", str(stage / "roadmap.md")])
            except SystemExit as exc:
                code = exc.code
        self.assertTrue(done)
        self.assertEqual(code, 0, err.getvalue())
        self.assertEqual((archive / "b.md").read_bytes(), b"B-STAYS\n", "the swapped-in folder's companion is never written")
        self.assertNotEqual((archive / "a.md").read_bytes(), b"A-OLD\n", "the checked main's own companion is the one rendered")

    def test_r9_pass15_a1_an_editor_s_copy_of_the_exact_render_is_never_rolled_back(self) -> None:
        """r9 pass 15 A1: --out roadmap.md; during the staged file's fsync an editor copies the exact render (a saved copy) to roadmap.md.
        The install refused it (absent at the backup) or the compare did (OLD at the backup), but the rollback compared bytes only, took
        the editor's file for this run's, and removed it or restored OLD over it, printing 'no output file was changed'. Only a file
        this run installed (by identity) is restored or removed: the editor's copy is kept and named."""
        for case in ("absent at the backup", "OLD at the backup"):
            with self.subTest(case=case):
                root = self.tmp_root()
                out = root / "roadmap.md"
                if case == "OLD at the backup":
                    out.write_bytes(b"OLD\n")
                saved = render_roadmap.render(self.EMPTY).encode("utf-8")
                state, real_fsync = {"copied": False}, os.fsync

                def fsync(fd):
                    real_fsync(fd)
                    if not state["copied"]:
                        state["copied"] = True
                        tmp = root / "editor.tmp"
                        tmp.write_bytes(saved)
                        os.replace(tmp, out)   # the editor's own save: a new file holding exactly the render's bytes
                err = io.StringIO()
                with mock.patch.object(os, "fsync", fsync), contextlib.redirect_stderr(err):
                    try:
                        code = render_roadmap.main(["--card-queue", str(root / "q.json"), "--out", str(out)])
                    except SystemExit as exc:
                        code = exc.code
                self.assertTrue(state["copied"])
                self.assertEqual(code, 2, err.getvalue())
                self.assertEqual(out.read_bytes(), saved, "the editor's file is kept")
                self.assertNotIn("no output file was changed", err.getvalue())
                self.assertIn("another writer", err.getvalue())

    @unittest.skipIf(os.name == "nt", "the hard-link install is the POSIX route; Windows installs with os.rename")
    def test_r9_pass15_a3_a_new_output_keeps_the_umask_mode(self) -> None:
        """r9 pass 15 A3: with umask 0222 a new output must be 0444; the POSIX install linked the staged file and then cleared its temp
        name with _remove, which first set the write bit on the shared inode (0644). The temp name is unlinked as it is."""
        root = self.tmp_root()
        out, parked = root / "roadmap.md", root / "roadmap-parked.md"
        old = os.umask(0o222)
        try:
            code, err = self.cli_again_code(out, parked)
        finally:
            os.umask(old)
        self.assertEqual(code, 0, err)
        self.assertEqual((stat.S_IMODE(out.stat().st_mode), stat.S_IMODE(parked.stat().st_mode)), (0o444, 0o444))

    def test_r10_pass15_a2_a4_no_output_is_read_by_its_live_path(self) -> None:
        """r9 pass 15 A2, A4 (class sweep): every output read (the backup, _put's compare, the rollback's _compare and _this_run_wrote,
        the read-back, --check's _stale, the pointer) goes through _read_output, which reads through the held folder and refuses a
        non-regular entry without blocking. Path.read_bytes on an output, anywhere in a run, is the defect: it follows the live path and
        opens a FIFO for a blocking read."""
        root = self.tmp_root()
        out, parked = root / "roadmap.md", root / "roadmap-parked.md"
        real_path_read, seen = Path.read_bytes, []

        def path_read(self_path):
            if Path(self_path) in (out, parked):
                seen.append(str(self_path))
            return real_path_read(self_path)
        runs = (("first write", ()), ("rewrite", ()), ("check", ("--check",)), ("bare --out", None), ("failed write", ()))
        for label, extra in runs:
            with self.subTest(run=label):
                seen.clear()
                failing = (mock.patch.object(render_roadmap, "_put", self.failing_write(parked, PermissionError(13, "denied (test)")))
                           if label == "failed write" else contextlib.nullcontext())
                with mock.patch.object(Path, "read_bytes", path_read), failing:
                    if extra is None:
                        err = io.StringIO()
                        with contextlib.redirect_stderr(err):
                            code = render_roadmap.main(["--card-queue", str(root / "q.json"), "--out", str(out)])
                    else:
                        code, _err = self.cli_again_code(out, parked, *extra)
                self.assertIn(code, (0, 2))
                self.assertEqual(seen, [], "an output read by its live path")

    def test_r10_pass15_a4_a_non_regular_entry_is_refused_not_read(self) -> None:
        """r9 pass 15 A4: _read_output refuses a name that is not a regular file (a device here; a FIFO on POSIX below) with a typed
        OSError, never a read of it."""
        with self.assertRaises(OSError) as raised:
            render_roadmap._read_output(Path(os.devnull))
        self.assertIsInstance(raised.exception, render_roadmap._NotRegular)
        self.assertIn("not a regular file", str(raised.exception))

    @unittest.skipUnless(hasattr(os, "mkfifo") and hasattr(signal, "SIGALRM"), "a FIFO in the file system is POSIX")
    def test_r10_pass15_a4_a_fifo_made_after_the_probe_is_refused_without_blocking(self) -> None:
        """r9 pass 15 A4: parked.md is absent at the probe; a FIFO with no writer is made there before the backup read. The backup read
        opened it for a blocking read and the CLI never returned. Now it is refused (exit 2, nothing written) within the alarm."""
        root = self.tmp_root()
        out, parked = root / "roadmap.md", root / "roadmap-parked.md"
        real_still, state = render_roadmap._FolderHold.still, {"made": False}

        def still(self_hold, target):
            if Path(target) == parked and not state["made"] and not os.path.lexists(parked):
                os.mkfifo(parked)
                state["made"] = True
            return real_still(self_hold, target)

        def alarm(_signum, _frame):
            raise TimeoutError("the run blocked on the FIFO")
        previous = signal.signal(signal.SIGALRM, alarm)
        signal.alarm(20)
        try:
            with mock.patch.object(render_roadmap._FolderHold, "still", still):
                code, err = self.cli_again_code(out, parked)
        finally:
            signal.alarm(0)
            signal.signal(signal.SIGALRM, previous)
        self.assertTrue(state["made"])
        self.assertEqual(code, 2, err)
        self.assertIn("not a regular file", err)
        self.assertFalse(out.exists(), "nothing is written")
        self.assertTrue(stat.S_ISFIFO(os.lstat(parked).st_mode))
        with self.assertRaises(render_roadmap._NotRegular):
            render_roadmap._read_output(parked)

    @unittest.skipIf(os.name == "nt" or os.open not in os.supports_dir_fd, "the read through the held folder is the POSIX route")
    def test_r10_pass15_a2_check_reads_the_held_folder_not_a_folder_rotated_in(self) -> None:
        """r9 pass 15 A2: --check with --parked-out archive/parked.md holding OLD-P. After archive is held, a folder holding the expected
        parked bytes is rotated in for the parked read and rotated back before the final identity probes. _stale read by the live path,
        saw the expected bytes, and --check exited 0. It reads through the held folder: OLD-P is stale, exit 1."""
        root = self.tmp_root()
        stage, archive, sub = root / "stage", root / "archive", root / "sub"
        for folder in (stage, archive, sub):
            folder.mkdir()
        out, parked = stage / "roadmap.md", archive / "parked.md"
        self.assertEqual(self.cli_again_code(out, parked)[0], 0)
        (sub / "parked.md").write_bytes(parked.read_bytes())
        parked.write_bytes(b"OLD-P\n")
        real_add, real_still, state = render_roadmap._FolderHold.add, render_roadmap._FolderHold.still, {"rotated": 0, "back": 0}

        def add(self_hold, folder, expected):
            real_add(self_hold, folder, expected)
            if folder == str(archive) and not state["rotated"]:
                os.rename(archive, root / "archive-aside")
                os.rename(sub, archive)
                state["rotated"] += 1

        def still(self_hold, target):
            if Path(target).parent == archive and state["rotated"] and not state["back"]:
                os.rename(archive, sub)
                os.rename(root / "archive-aside", archive)
                state["back"] += 1
            return real_still(self_hold, target)
        with mock.patch.object(render_roadmap._FolderHold, "add", add), mock.patch.object(render_roadmap._FolderHold, "still", still):
            code, err = self.cli_again_code(out, parked, "--check")
        self.assertEqual((state["rotated"], state["back"]), (1, 1))
        self.assertEqual(code, 1, err)
        self.assertIn("%s is stale" % parked, err)

    def test_r10_pass16_a1_a_folder_absent_at_the_hold_is_read_as_absent(self) -> None:
        """r10 pass 16 A1: --check --parked-out park/roadmap-parked.md with park/ absent at the hold. A publisher puts park/ holding the
        exact parked render in place for the read and withdraws it before the final still(). The read went by the live path, matched,
        and --check exited 0 with no parked file on disk. A folder held as absent has no output in it: the parked file is missing."""
        root = self.tmp_root()
        out, park = root / "roadmap.md", root / "park"
        park.mkdir()
        parked = park / "roadmap-parked.md"
        self.assertEqual(self.cli_again_code(out, parked)[0], 0)
        exact = parked.read_bytes()
        parked.unlink()
        park.rmdir()
        real_read, state = render_roadmap._read_output, {"published": 0}

        def read(target, *args, **kwargs):
            if Path(target) != parked or state["published"]:
                return real_read(target, *args, **kwargs)
            park.mkdir()
            parked.write_bytes(exact)
            state["published"] += 1
            try:
                return real_read(target, *args, **kwargs)
            finally:
                parked.unlink()
                park.rmdir()
        with mock.patch.object(render_roadmap, "_read_output", read):
            code, err = self.cli_again_code(out, parked, "--check")
        self.assertEqual(state["published"], 1)
        self.assertFalse(park.exists())
        self.assertEqual(code, 1, err)
        self.assertIn("%s is missing" % parked, err)

    def test_r10_pass16_a2_put_refuses_when_the_live_folder_is_not_the_held_one(self) -> None:
        """r10 pass 16 A2: _put compared the held folder's entry and replaced the live path's, so a folder rotated in after still()
        had its own draft overwritten. _put compares the entry it replaces (the live path) and, right before the install, refuses when
        the live folder is not the held one. The rotation is modelled by a hold whose recorded identity is not the live folder's (on
        Windows the hold blocks a real rotation)."""
        root = self.tmp_root()
        folder = root / "out"
        folder.mkdir()
        target = folder / "roadmap.md"
        target.write_bytes(b"old main")
        hold = render_roadmap._FolderHold({str(folder): render_roadmap._folder_seen(folder)}, write=True)
        try:
            name, fd, ident = hold.held[0]
            hold.held[0] = (name, fd, (ident[0], ident[1] + 1))   # the live folder is no longer the one held
            for expect in (b"old main", render_roadmap._ANY):
                with self.subTest(expect=expect if expect is not render_roadmap._ANY else "any"):
                    with self.assertRaises(OSError):
                        render_roadmap._put(target, b"rendered", expect)
                    self.assertEqual(target.read_bytes(), b"old main", "the live folder's file is never replaced")
            self.assertEqual(sorted(p.name for p in folder.iterdir()), ["roadmap.md"], "no temp file is left")
        finally:
            hold.close()

    @unittest.skipIf(os.name == "nt" or not hasattr(os, "geteuid") or os.geteuid() == 0,
                     "POSIX mode bits for an unprivileged process; Windows always grants the owner read")
    def test_r10_pass16_a3_a_umask_that_makes_a_new_output_unreadable_is_refused_before_any_write(self) -> None:
        """r10 pass 16 A3: umask 0444 makes a new output mode 0222. Both outputs were installed, the read-back got EACCES, and the run
        exited 2 with both files left (a retry then refused them as unreadable). The run refuses before any write: nothing is made."""
        root = self.tmp_root()
        out, parked = root / "roadmap.md", root / "roadmap-parked.md"
        old = os.umask(0o444)
        try:
            code, err = self.cli_again_code(out, parked)
        finally:
            os.umask(old)
        self.assertEqual(code, 2, err)
        self.assertIn("umask", err)
        self.assertIn("no output file was changed", err)
        self.assertFalse(out.exists() or parked.exists())
        self.assertEqual(sorted(p.name for p in root.iterdir()), ["q.json"])

    @contextlib.contextmanager
    def group_readable_only(self, old: Path):
        """A POSIX access model that runs on every host (r11 pass 17 A1): `old` belongs to another user, mode 0040, and this process reads
        it as a group member; every other file is this process's own, so a chmod that drops the owner read bit makes it unreadable."""
        real_open, real_fstat, real_stat, real_chmod = os.open, os.fstat, os.stat, os.chmod

        def key(st):
            return (st.st_dev, st.st_ino)
        foreign = key(real_stat(old))
        modes = {foreign: 0o040}

        class Shown:
            def __init__(self, st) -> None:
                self._st, self.st_mode = st, stat.S_IFREG | modes[key(st)]

            def __getattr__(self, name: str):
                return getattr(self._st, name)

        def shown(st):
            return Shown(st) if key(st) in modes else st

        def open_(path, flags, *args, **kwargs):
            fd = real_open(path, flags, *args, **kwargs)
            owned = key(real_fstat(fd))
            if owned != foreign and not modes.get(owned, 0o600) & stat.S_IRUSR:
                os.close(fd)
                raise PermissionError(13, "Permission denied (model)", str(path))
            return fd

        def chmod(path, mode, *args, **kwargs):
            modes[key(real_stat(path))] = mode
        with mock.patch.object(os, "open", open_), mock.patch.object(os, "fstat", lambda fd: shown(real_fstat(fd))), \
                mock.patch.object(os, "stat", lambda *args, **kwargs: shown(real_stat(*args, **kwargs))), \
                mock.patch.object(os, "chmod", chmod), \
                mock.patch.object(render_roadmap, "_reads_any_mode", lambda: False, create=True):
            yield
        self.assertIs(os.chmod, real_chmod)

    def test_r11_pass17_a1_an_output_whose_mode_this_run_could_not_read_back_is_refused_before_any_write(self) -> None:
        """r11 pass 17 A1: roadmap.md is another user's, mode 0040, readable through its group. The replacement kept 0040 but was this
        run's own file, so the read-back got EACCES and the run exited 2 with the old bytes gone. Either file of the pair is refused
        before any write."""
        for case in ("main", "parked"):
            with self.subTest(case=case):
                root = self.tmp_root()
                out, parked = root / "roadmap.md", root / "roadmap-parked.md"
                out.write_bytes(b"old main\n")
                parked.write_bytes(b"old parked\n")
                with self.group_readable_only(out if case == "main" else parked):
                    code, err = self.cli_again_code(out, parked)
                self.assertEqual(code, 2, err)
                self.assertEqual((out.read_bytes(), parked.read_bytes()), (b"old main\n", b"old parked\n"), err)
                self.assertIn("mode 040", err)
                self.assertIn("no output file was changed", err)
                self.assertEqual(sorted(p.name for p in root.iterdir()), ["q.json", "roadmap-parked.md", "roadmap.md"])

    def test_r11_pass17_a1_put_refuses_a_mode_dropped_after_the_backup(self) -> None:
        """r11 pass 17 A1 sibling: the mode changed to 0040 after main()'s backup read. _put refuses right before the replace."""
        root = self.tmp_root()
        target = root / "roadmap.md"
        target.write_bytes(b"old main\n")
        with self.group_readable_only(target):
            with self.assertRaises(OSError):
                render_roadmap._put(target, b"rendered\n", b"old main\n")
        self.assertEqual(target.read_bytes(), b"old main\n")
        self.assertEqual(sorted(p.name for p in root.iterdir()), ["q.json", "roadmap.md"], "no temp file is left")

    def test_r11_pass17_a2_the_mode_is_never_taken_from_a_passing_entry(self) -> None:
        """r11 pass 17 A2: a sync process shows a read-only entry at the output's name only while _put stats it. A new output took that
        entry's mode instead of 0666 less the umask; an existing one (sibling) lost its own mode. A new output's mode comes from the
        umask alone, and a replaced one's from the very file whose bytes were compared."""
        for case in ("absent", "existing"):
            with self.subTest(case=case):
                root = self.tmp_root()
                target, aside, control = root / "roadmap.md", root / "aside", root / "control"
                control.write_bytes(b"control\n")
                if case == "existing":
                    target.write_bytes(b"old main\n")
                real_stat = os.stat

                def stat_(path, *args, **kwargs):
                    if not isinstance(path, (str, Path)) or Path(path) != target:
                        return real_stat(path, *args, **kwargs)
                    if case == "existing":
                        os.replace(target, aside)
                    target.write_bytes(b"passing\n")
                    os.chmod(target, stat.S_IREAD)
                    try:
                        return real_stat(path, *args, **kwargs)
                    finally:
                        os.chmod(target, stat.S_IREAD | stat.S_IWRITE)
                        os.unlink(target)
                        if case == "existing":
                            os.replace(aside, target)
                with mock.patch.object(os, "stat", stat_):
                    render_roadmap._put(target, b"rendered\n", None if case == "absent" else b"old main\n")
                self.assertEqual(target.read_bytes(), b"rendered\n")
                self.assertEqual(oct(stat.S_IMODE(target.stat().st_mode)), oct(stat.S_IMODE(control.stat().st_mode)))


GENERATED_FROM_LINE_RX = re.compile(r"^generated_from: \S+$", re.MULTILINE)


if __name__ == "__main__":
    unittest.main()
