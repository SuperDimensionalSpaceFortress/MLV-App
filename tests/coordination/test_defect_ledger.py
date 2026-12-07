"""FACTORY-ESCAPE-REGRESSION-DISCIPLINE-1: the defect-dispositions block is EVIDENCE-ONLY.

Every input is synthetic under a temp dir; nothing reads the real fleet-runs or .claude-state. The contract
these rows pin: render shows each demonstrated defect's regression evidence and never invents a value (a
missing field reads MISSING); splice is idempotent and leaves bytes outside the markers alone; check prints
one line and ALWAYS exits 0; escapes counts merged defects, reverts, non-flake merge_group failures and
repeat failures inside a window and also always exits 0.
"""
import importlib.util
import json
import math
import os
import re
import subprocess
import sys
import tempfile
import time
import unittest
from fractions import Fraction
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOOL = os.path.join(ROOT, "tools", "coordination", "defect_ledger.py")
_spec = importlib.util.spec_from_file_location("defect_ledger", TOOL)
dl = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(dl)

PR = 700
HEAD = "a" * 40
OLD = "b" * 40
NEW = "c" * 40
NOW = "2026-10-24T20:00:00Z"


def rec(**kw):
    """A complete `fixed` record; override or delete (value None) fields per test."""
    base = {
        "schema": "defect-ledger.v1", "pr": PR, "head_sha": HEAD, "recorded_utc": "2026-10-24T12:00:00Z",
        "defect_id": "D1", "source": "key opus run review-pr700-opus-r1-20261024T0300Z",
        "claim": "splice drops text after a second marker",
        "regression_test": "tests/coordination/test_x.py::test_splice_keeps_tail",
        "old_red_sha": OLD, "new_green_sha": NEW,
        "combination_tests": ["tests/coordination/test_x.py::test_splice_two_markers_plus_crlf"],
        "disposition": "fixed",
    }
    base.update(kw)
    return {k: v for k, v in base.items() if v is not None}


def rows_of(block):
    return [ln for ln in block.splitlines() if ln.startswith("| ") and not ln.startswith("| Defect")]


def body_with(records, intro=b"intro\n"):
    return dl.splice(intro, dl.render(PR, HEAD, records).encode("utf-8"))


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="") as fh:
        fh.write(text)


class RenderTests(unittest.TestCase):
    def setUp(self):
        self.records = [
            rec(),
            rec(defect_id="D2", disposition="distinguished: the old path never reached this branch",
                regression_test="n/a: distinguished", old_red_sha="n/a", new_green_sha="n/a",
                combination_tests="none", combination_reason="no code change"),
            rec(defect_id="D3", disposition="deferred: PLAYBACK-EXAMPLE-1", regression_test="n/a: deferred",
                old_red_sha="n/a", new_green_sha="n/a", combination_tests=[], combination_reason="owned by the named card"),
            rec(defect_id="D4", regression_test=None, old_red_sha=None, combination_tests=None, claim=None),
        ]
        self.block = dl.render(PR, HEAD, self.records)

    def _row(self, needle):
        hits = [r for r in rows_of(self.block) if needle in r]
        self.assertEqual(len(hits), 1, (needle, self.block))
        return hits[0]

    def test_block_is_framed_and_titled(self):
        self.assertTrue(self.block.startswith(dl.BEGIN + "\n## Defect dispositions"))
        self.assertTrue(self.block.endswith(dl.END))
        self.assertIn(HEAD, self.block)

    def test_fixed_row_shows_every_field_and_sha8(self):
        row = self._row("| D1 |")
        self.assertIn("review-pr700-opus-r1-20261024T0300Z", row)
        self.assertIn("splice drops text after a second marker", row)
        self.assertIn("tests/coordination/test_x.py::test_splice_keeps_tail", row)
        self.assertIn("old: RED on %s / new: GREEN on %s" % (OLD[:8], NEW[:8]), row)
        self.assertIn("test_splice_two_markers_plus_crlf", row)
        self.assertTrue(row.rstrip().endswith("| fixed |"), row)
        self.assertNotIn(OLD, row)  # the evidence column is sha8, never the full hash

    def test_distinguished_and_deferred_rows_carry_their_reason_or_card(self):
        self.assertTrue(self._row("| D2 |").rstrip().endswith(
            "| distinguished: the old path never reached this branch |"))
        self.assertIn("none (reason: no code change)", self._row("| D2 |"))
        self.assertTrue(self._row("| D3 |").rstrip().endswith("| deferred: PLAYBACK-EXAMPLE-1 |"))
        self.assertIn("none (reason: owned by the named card)", self._row("| D3 |"))

    def test_missing_fields_render_MISSING_and_are_never_invented(self):
        row = self._row("| D4 |")
        self.assertEqual(row.count("MISSING"), 4, row)  # claim, regression test, old sha, combination tests
        self.assertIn("old: MISSING / new: GREEN on %s" % NEW[:8], row)
        bare = dl.render(PR, HEAD, [{"defect_id": "D9"}])
        row = [r for r in rows_of(bare) if "| D9 |" in r][0]
        self.assertGreaterEqual(row.count("MISSING"), 6, row)
        self.assertNotIn("fixed", row)

    def test_sha_in_evidence_column_is_shown_as_given_up_to_eight(self):
        short = dl.render(PR, HEAD, [rec(old_red_sha="abc1234", new_green_sha="def5678")])
        self.assertIn("old: RED on abc1234 / new: GREEN on def5678", short)
        full = dl.render(PR, HEAD, [rec()])
        hexes = set(re.findall(r"\b[0-9a-f]{8,}\b", full))
        self.assertEqual(hexes, {OLD[:8], NEW[:8], HEAD}, hexes)

    def test_pipe_and_newline_in_a_value_cannot_break_the_row(self):
        row = rows_of(dl.render(PR, HEAD, [rec(claim="a | b\nc")]))[0]
        self.assertEqual(len(dl.split_row(row)), 7, row)

    def test_malformed_records_render_unreadable_rows_not_crash(self):
        block = dl.render(PR, HEAD, ["not a dict", rec(claim=["list", "not", "str"]), rec()])
        rows = rows_of(block)
        self.assertEqual(len(rows), 3)
        self.assertEqual([r.count("unreadable") for r in rows[:2]], [7, 7])
        self.assertEqual(rows[2].count("unreadable"), 0)

    def test_empty_list_renders_an_empty_table(self):
        block = dl.render(PR, HEAD, [])
        self.assertEqual(rows_of(block), [])
        self.assertIn("| Defect |", block)

    def test_short_head_is_rejected(self):
        with self.assertRaises(ValueError):
            dl.render(PR, "abc123", [])

    def test_render_is_deterministic(self):
        self.assertEqual(self.block, dl.render(PR, HEAD, self.records))


class SpliceTests(unittest.TestCase):
    def setUp(self):
        self.block = dl.render(PR, HEAD, [rec()]).encode("utf-8")

    def test_append_when_absent(self):
        out = dl.splice(b"# Title\n\nbody text\n", self.block)
        self.assertTrue(out.startswith(b"# Title\n\nbody text\n"))
        self.assertEqual(out.count(dl.BEGIN.encode()), 1)
        self.assertTrue(out.endswith(dl.END.encode() + b"\n"))

    def test_append_to_empty_body(self):
        self.assertTrue(dl.splice(b"", self.block).startswith(dl.BEGIN.encode()))

    def test_replace_when_present_keeps_outside_bytes(self):
        before, after = b"head \xc3\xa9 text\r\n\r\n", b"\r\n\r\ntail  \t\r\nno newline"
        body = before + dl.BEGIN.encode() + b"\nOLD\n" + dl.END.encode() + after
        out = dl.splice(body, self.block)
        self.assertTrue(out.startswith(before))
        self.assertTrue(out.endswith(after))
        self.assertNotIn(b"OLD", out)
        self.assertEqual(out.count(dl.BEGIN.encode()), 1)

    def test_idempotent(self):
        once = dl.splice(b"intro\n", self.block)
        self.assertEqual(dl.splice(once, self.block), once)
        crlf = dl.splice(b"intro\r\n", self.block)
        self.assertEqual(dl.splice(crlf, self.block), crlf)
        self.assertNotIn(b"\r\r", crlf)
        self.assertEqual(crlf.count(b"\n"), crlf.count(b"\r\n"))

    def test_second_render_with_new_records_changes_only_the_block(self):
        first = dl.splice(b"A\n", self.block)
        newer = dl.render(PR, HEAD, [rec(defect_id="D77")]).encode("utf-8")
        second = dl.splice(first, newer)
        self.assertTrue(second.startswith(b"A\n"))
        self.assertIn(b"D77", second)
        self.assertNotIn(b"| D1 |", second)

    def test_block_file_with_no_pair_is_refused(self):
        with self.assertRaises(ValueError):
            dl.splice(b"x\n", b"no markers here")


class CheckTests(unittest.TestCase):
    def test_ok_counts_rows(self):
        self.assertEqual(dl.check(body_with([rec(), rec(defect_id="D2")])), "DEFECT_LEDGER ok n=2")

    def test_ok_for_an_empty_table(self):
        self.assertEqual(dl.check(body_with([])), "DEFECT_LEDGER ok n=0")

    def test_ok_for_distinguished_and_deferred_rows_that_state_their_reason(self):
        records = [rec(defect_id="D2", disposition="distinguished: not our code", regression_test="n/a",
                       old_red_sha="n/a", new_green_sha="n/a", combination_tests="none", combination_reason="n/a"),
                   rec(defect_id="D3", disposition="deferred: SOME-CARD-1", regression_test="n/a",
                       old_red_sha="n/a", new_green_sha="n/a", combination_tests="none", combination_reason="n/a")]
        self.assertEqual(dl.check(body_with(records)), "DEFECT_LEDGER ok n=2")

    def test_missing(self):
        self.assertEqual(dl.check(b"just a body"), "DEFECT_LEDGER WARN missing")
        self.assertEqual(dl.check(b""), "DEFECT_LEDGER WARN missing")

    def test_incomplete_row_with_MISSING(self):
        line = dl.check(body_with([rec(), rec(defect_id="D2", claim=None)]))
        self.assertEqual(line, "DEFECT_LEDGER WARN incomplete rows=D2")

    def test_incomplete_fixed_row_without_red_on_old_evidence(self):
        for kw in ({"old_red_sha": "n/a"}, {"old_red_sha": "not-a-sha"}, {"new_green_sha": "n/a"}):
            line = dl.check(body_with([rec(**kw)]))
            self.assertEqual(line, "DEFECT_LEDGER WARN incomplete rows=D1", (kw, line))

    def test_incomplete_fixed_row_without_combination_test_or_reason(self):
        for kw in ({"combination_tests": []}, {"combination_tests": "none"}, {"combination_tests": ["none"]}):
            line = dl.check(body_with([rec(**kw)]))
            self.assertEqual(line, "DEFECT_LEDGER WARN incomplete rows=D1", (kw, line))
        reasoned = dl.check(body_with([rec(combination_tests=[], combination_reason="pure rename, no neighbour edge")]))
        self.assertEqual(reasoned, "DEFECT_LEDGER ok n=1")

    def test_incomplete_names_every_bad_row(self):
        line = dl.check(body_with([rec(), rec(defect_id="D2", old_red_sha="n/a"), rec(defect_id="D3", source=None)]))
        self.assertEqual(line, "DEFECT_LEDGER WARN incomplete rows=D2,D3")

    def test_disposition_must_be_one_of_the_three_forms(self):
        for bad in ("wontfix", "distinguished", "deferred", "deferred: lowercase card", "distinguished:  "):
            line = dl.check(body_with([rec(disposition=bad)]))
            self.assertEqual(line, "DEFECT_LEDGER WARN incomplete rows=D1", (bad, line))

    def test_unreadable(self):
        self.assertTrue(dl.check(b"\xff\xfe").startswith("DEFECT_LEDGER WARN unreadable"))
        torn = (dl.BEGIN + "\n## Defect dispositions\n| Defect | x |\n|---|---|\n| only | three | cells |\n" + dl.END)
        self.assertTrue(dl.check(torn.encode()).startswith("DEFECT_LEDGER WARN unreadable"))
        self.assertTrue(dl.check(body_with(["junk"])).startswith("DEFECT_LEDGER WARN unreadable"))


class AdversarialTests(unittest.TestCase):
    """This card's own discipline applied to itself: each defect combined with a neighbouring edge."""

    def setUp(self):
        self.block = dl.render(PR, HEAD, [rec()]).encode("utf-8")
        self.good = dl.splice(b"keep me\n", self.block)

    def test_two_begin_markers_never_read_as_ok_and_splice_refuses(self):
        body = self.good + b"\n" + dl.BEGIN.encode() + b"\nstray\n"
        line = dl.check(body)
        self.assertTrue(line.startswith("DEFECT_LEDGER WARN"), line)
        self.assertNotEqual(line.split(" n=")[0], "DEFECT_LEDGER ok")
        with self.assertRaises(ValueError):
            dl.splice(body, self.block)

    def test_begin_without_end_warns_and_splice_neither_duplicates_nor_drops_text(self):
        body = b"prose\n" + dl.BEGIN.encode() + b"\nmore prose\n"
        self.assertTrue(dl.check(body).startswith("DEFECT_LEDGER WARN unreadable"))
        with self.assertRaises(ValueError):
            dl.splice(body, self.block)
        with tempfile.TemporaryDirectory() as tmp:
            bf, kf, out = (os.path.join(tmp, n) for n in ("body.md", "block.md", "out.md"))
            with open(bf, "wb") as fh:
                fh.write(body)
            with open(kf, "wb") as fh:
                fh.write(self.block)
            proc = subprocess.run([sys.executable, TOOL, "splice", "--body-file", bf, "--block-file", kf,
                                   "--out", out], capture_output=True)
            self.assertEqual(proc.returncode, 2)
            self.assertFalse(os.path.exists(out))
            with open(bf, "rb") as fh:
                self.assertEqual(fh.read(), body)

    def test_end_before_begin(self):
        body = (dl.END + "\n" + dl.BEGIN + "\n").encode()
        self.assertTrue(dl.check(body).startswith("DEFECT_LEDGER WARN unreadable"))

    def test_fixed_row_with_equal_old_and_new_sha_is_incomplete(self):
        self.assertEqual(dl.check(body_with([rec(old_red_sha=OLD, new_green_sha=OLD)])),
                         "DEFECT_LEDGER WARN incomplete rows=D1")
        short = dl.check(body_with([rec(old_red_sha=OLD, new_green_sha=OLD[:8])]))
        self.assertEqual(short, "DEFECT_LEDGER WARN incomplete rows=D1")

    def test_equal_shas_combined_with_a_missing_combination_still_names_the_row_once(self):
        line = dl.check(body_with([rec(old_red_sha=OLD, new_green_sha=OLD, combination_tests=[])]))
        self.assertEqual(line, "DEFECT_LEDGER WARN incomplete rows=D1")

    def test_a_marker_string_inside_a_claim_cannot_forge_a_second_block(self):
        forged = dl.render(PR, HEAD, [rec(claim="x " + dl.END + " y " + dl.BEGIN)])
        self.assertEqual(forged.count(dl.BEGIN), 1)
        self.assertEqual(forged.count(dl.END), 1)


R1_HAPPY_BLOCK = "\n".join([
    "<!-- defect-dispositions:begin -->",
    "## Defect dispositions",
    "",
    "Evidence-only record (advisory, not a gate; schema `defect-ledger.v1`). PR #700, bound to head `%s`. One row "
    "per demonstrated defect: a regression test that fails on the old code and passes on the new, the adversarial "
    "combination tests, and a disposition (`fixed`, `distinguished: <reason>` or `deferred: <CARD>`). A field that "
    "is not recorded reads `MISSING`." % HEAD,
    "",
    "| Defect | Source | Claim | Regression test | Regression evidence | Combination tests | Disposition |",
    "|---|---|---|---|---|---|---|",
    "| D1 | key opus run review-pr700-opus-r1-20261024T0300Z | splice drops text after a second marker | "
    "tests/coordination/test_x.py::test_splice_keeps_tail | old: RED on %s / new: GREEN on %s | "
    "tests/coordination/test_x.py::test_splice_two_markers_plus_crlf | fixed |" % (OLD[:8], NEW[:8]),
    "",
    "<!-- defect-dispositions:end -->"])


def disposition_cell(block, defect_id):
    rows = [r for r in rows_of(block) if r.startswith("| %s |" % defect_id)]
    assert len(rows) == 1, (defect_id, block)
    return dl.split_row(rows[0])[6]


class BindingTests(unittest.TestCase):
    """Dot B1 on #667: a record is only presented as bound to this PR and head when it says so itself."""

    def _unbound(self, record, *reasons):
        block = dl.render(PR, HEAD, [record])
        cell = disposition_cell(block, record.get("defect_id", "D1"))
        self.assertTrue(cell.startswith("UNBOUND: "), cell)
        for reason in reasons:
            self.assertIn(reason, cell)
        self.assertNotEqual(cell, "fixed")
        line = dl.check(dl.splice(b"intro\n", block.encode("utf-8")))
        self.assertTrue(line.startswith("DEFECT_LEDGER WARN unbound=1"), line)
        self.assertFalse(line.startswith("DEFECT_LEDGER ok"), line)
        return block, cell

    def test_a_record_for_a_foreign_pr_is_marked_not_relabelled(self):
        block, cell = self._unbound(rec(pr=612), "pr 612 != 700")
        self.assertIn("recorded: fixed", cell)  # the record's own claim stays visible
        self.assertIn("test_splice_keeps_tail", block)  # and so does its evidence: the row is never dropped

    def test_a_record_for_a_stale_head_is_marked(self):
        stale = "1a2b3c4d" + "0" * 32
        self._unbound(rec(head_sha=stale), "head 1a2b3c4d != aaaaaaaa")

    def test_head_comparison_is_case_insensitive_and_needs_the_full_hash(self):
        block = dl.render(PR, HEAD, [rec(head_sha=HEAD.upper())])
        self.assertEqual(disposition_cell(block, "D1"), "fixed")
        self._unbound(rec(head_sha=HEAD[:8]), "head_sha")
        self._unbound(rec(head_sha=12345), "head_sha")

    def test_missing_pr_and_head_are_named(self):
        self._unbound(rec(pr=None), "pr MISSING")
        self._unbound(rec(head_sha=None), "head_sha MISSING")
        _block, cell = self._unbound(rec(pr=None, head_sha=None), "pr MISSING", "head_sha MISSING")
        self.assertNotIn("schema", cell)

    def test_a_record_with_a_wrong_or_missing_schema_is_marked(self):
        self._unbound(rec(schema="defect-ledger.v0"), "schema defect-ledger.v0")
        self._unbound(rec(schema=None), "schema MISSING")
        self._unbound(rec(schema="defect-ledger.V1"), "schema defect-ledger.V1")  # near-misses are not the schema

    def test_a_non_integer_pr_is_marked(self):
        self._unbound(rec(pr="six"), "pr ")
        self._unbound(rec(pr=True), "pr ")

    def test_a_mixed_list_marks_each_bad_row_and_the_header_counts_them(self):
        records = [rec(defect_id="OK"), rec(defect_id="FOREIGN", pr=612),
                   rec(defect_id="STALE", head_sha="1a2b3c4d" + "0" * 32), rec(defect_id="NOBIND", pr=None, head_sha=None)]
        block = dl.render(PR, HEAD, records)
        self.assertEqual(disposition_cell(block, "OK"), "fixed")
        for ident in ("FOREIGN", "STALE", "NOBIND"):
            self.assertTrue(disposition_cell(block, ident).startswith("UNBOUND: "), ident)
        self.assertEqual(len(rows_of(block)), 4)  # nothing is dropped
        self.assertRegex(block, r"1 of 4 records are bound")
        self.assertRegex(block, r"3 UNBOUND")
        line = dl.check(dl.splice(b"x\n", block.encode("utf-8")))
        self.assertEqual(line, "DEFECT_LEDGER WARN unbound=3 rows=FOREIGN,STALE,NOBIND")

    def test_unbound_and_incomplete_rows_are_both_reported(self):
        block = dl.render(PR, HEAD, [rec(defect_id="F", pr=612), rec(defect_id="BAD", old_red_sha="n/a")])
        line = dl.check(dl.splice(b"x\n", block.encode("utf-8")))
        self.assertEqual(line, "DEFECT_LEDGER WARN unbound=1 rows=F incomplete rows=BAD")

    def test_an_unreadable_record_counts_as_not_bound(self):
        block = dl.render(PR, HEAD, [rec(), "junk"])
        self.assertRegex(block, r"1 of 2 records are bound")

    def test_well_bound_input_renders_byte_identically_to_r1(self):
        self.assertEqual(dl.render(PR, HEAD, [rec()]), R1_HAPPY_BLOCK)
        self.assertEqual(dl.check(body_with([rec(), rec(defect_id="D2")])), "DEFECT_LEDGER ok n=2")
        self.assertNotIn("UNBOUND", dl.render(PR, HEAD, [rec(), rec(defect_id="D2")]))

    def test_cli_marks_exits_zero_and_check_still_exits_zero(self):
        with tempfile.TemporaryDirectory() as tmp:
            recs, body, blk, out = (os.path.join(tmp, n) for n in ("recs.json", "body.md", "block.md", "out.md"))
            write(recs, json.dumps([rec(), rec(defect_id="F", pr=612)]))
            write(body, "## Summary\n")
            r = _run("render", "--pr", str(PR), "--head", HEAD, "--records", recs)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("UNBOUND: pr 612 != 700", r.stdout)
            write(blk, r.stdout)
            self.assertEqual(_run("splice", "--body-file", body, "--block-file", blk, "--out", out).returncode, 0)
            c = _run("check", "--body-file", out)
            self.assertEqual(c.returncode, 0)
            self.assertEqual(c.stdout.strip(), "DEFECT_LEDGER WARN unbound=1 rows=F")


def _run(*argv, **kw):
    return subprocess.run([sys.executable, TOOL] + list(argv), capture_output=True, text=True, **kw)


class CliTests(unittest.TestCase):
    def test_check_always_exits_zero_with_one_line(self):
        with tempfile.TemporaryDirectory() as tmp:
            good = os.path.join(tmp, "good.md")
            with open(good, "wb") as fh:
                fh.write(body_with([rec()]))
            bad = os.path.join(tmp, "bad.md")
            with open(bad, "wb") as fh:
                fh.write(body_with([rec(old_red_sha="n/a")]))
            plain = os.path.join(tmp, "plain.md")
            write(plain, "nothing here")
            binary = os.path.join(tmp, "bin.md")
            with open(binary, "wb") as fh:
                fh.write(b"\xff\xfe\x00")
            cases = [(good, "DEFECT_LEDGER ok n=1"), (bad, "DEFECT_LEDGER WARN incomplete rows=D1"),
                     (plain, "DEFECT_LEDGER WARN missing"),
                     (os.path.join(tmp, "absent.md"), "DEFECT_LEDGER WARN unreadable"),
                     (binary, "DEFECT_LEDGER WARN unreadable")]
            for path, want in cases:
                proc = _run("check", "--body-file", path)
                self.assertEqual(proc.returncode, 0, (path, proc.stderr))
                self.assertEqual(len(proc.stdout.splitlines()), 1, proc.stdout)
                self.assertTrue(proc.stdout.startswith(want), (proc.stdout, want))
            for bad_argv in (["check"], ["check", "--bogus"], ["check", "--body-file"]):
                proc = _run(*bad_argv)
                self.assertEqual(proc.returncode, 0, bad_argv)
                self.assertTrue(proc.stdout.startswith("DEFECT_LEDGER WARN unreadable"), proc.stdout)

    def test_render_then_splice_then_check_end_to_end(self):
        with tempfile.TemporaryDirectory() as tmp:
            recs, body, blk, out = (os.path.join(tmp, n) for n in ("recs.json", "body.md", "block.md", "out.md"))
            write(recs, json.dumps([rec(), rec(defect_id="D2")]))
            write(body, "## Summary\n\nhello\n")
            r = _run("render", "--pr", str(PR), "--head", HEAD, "--records", recs)
            self.assertEqual(r.returncode, 0, r.stderr)
            write(blk, r.stdout)
            s = _run("splice", "--body-file", body, "--block-file", blk, "--out", out)
            self.assertEqual(s.returncode, 0, s.stderr)
            self.assertEqual(_run("check", "--body-file", out).stdout.strip(), "DEFECT_LEDGER ok n=2")

    def test_render_of_an_unreadable_records_file_still_exits_zero_with_an_unreadable_row(self):
        with tempfile.TemporaryDirectory() as tmp:
            recs = os.path.join(tmp, "recs.json")
            write(recs, "{not json")
            r = _run("render", "--pr", str(PR), "--head", HEAD, "--records", recs)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(r.stdout.count("unreadable"), 7, r.stdout)
            gone = _run("render", "--pr", str(PR), "--head", HEAD, "--records", os.path.join(tmp, "absent.json"))
            self.assertEqual(gone.returncode, 0)
            self.assertIn("unreadable", gone.stdout)


def ago(days):
    return dl.fmt_utc(dl.parse_utc(NOW) - days * 86400)


def _event(event, days_ago, **kw):
    utc = dl.fmt_utc(dl.parse_utc(NOW) - days_ago * 86400)
    return dict({"event": event, "utc": utc}, **kw)


class EscapesTests(unittest.TestCase):
    """Window = 7 days ending at NOW. 2 merged-defect records, 1 revert, 1 flake, 1 real merge_group failure."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.dir = self._tmp.name
        self.recdir = os.path.join(self.dir, "records")
        self.log = os.path.join(self.dir, "merged.jsonl")
        self.flakes = os.path.join(self.dir, "flakes.txt")
        write(self.flakes, "# known flakes\ntests.test_flaky::test_sometimes\n")
        self.events = [
            _event("merged", 2, pr=701), _event("merged", 3, pr=702), _event("merged", 9, pr=703),
            _event("revert", 1, sha="f" * 40, title='Revert "x"'),
            _event("merge_group_failure", 2, run_id="9001", test_id="tests.test_flaky::test_sometimes", pr=701),
            _event("merge_group_failure", 4, run_id="9002", test_id="tests.test_real::test_broken", pr=702),
            _event("merge_group_failure", 12, run_id="9003", test_id="tests.test_old::test_gone", pr=703),
        ]
        self._write_log()
        self.records = [
            rec(pr=701, defect_id="A", recorded_utc=dl.fmt_utc(dl.parse_utc(NOW) - 2 * 86400),
                fixed_utc=ago(1.5), regression_test="t.py::test_a", claim="claim alpha"),
            rec(pr=702, defect_id="B", recorded_utc=dl.fmt_utc(dl.parse_utc(NOW) - 3 * 86400),
                fixed_utc=ago(2.5), regression_test="t.py::test_b", claim="claim beta"),
            rec(pr=703, defect_id="OLD", recorded_utc=dl.fmt_utc(dl.parse_utc(NOW) - 8 * 86400),
                fixed_utc=ago(8), regression_test="t.py::test_old", claim="claim gamma"),
        ]
        self._write_records(self.records)

    def _write_log(self):
        write(self.log, "\n".join(json.dumps(e) for e in self.events) + "\n")

    def _write_records(self, records):
        write(os.path.join(self.recdir, "pr.json"), json.dumps(records))

    def _escapes(self, **kw):
        args = dict(merged_log=self.log, records_dir=self.recdir, since_days=7, known_flakes=self.flakes, now=NOW)
        args.update(kw)
        return dl.escapes(**args)

    def test_exact_counts_for_a_seven_day_window(self):
        lines = self._escapes()
        self.assertEqual(lines[0], "ESCAPES window=7d merged_defects=2 reverts=1 nonflake_merge_group_failures=1 "
                                   "repeat_failures=0 undetermined=0", lines)

    def test_one_line_per_counted_item_with_its_source(self):
        text = "\n".join(self._escapes())
        self.assertEqual(len([ln for ln in self._escapes() if ln.startswith("ESCAPE merged_defect ")]), 2)
        self.assertIn("ESCAPE merged_defect A pr=701 src=", text)
        self.assertIn("ESCAPE merge_group_failure run=9002 test=tests.test_real::test_broken pr=702", text)
        self.assertIn("ESCAPE revert sha=%s" % ("f" * 8), text)
        self.assertNotIn("9001", text)  # the flake is excluded
        self.assertNotIn("9003", text)  # day 12 is outside the window
        self.assertNotIn("claim gamma", text)  # the day-8 record is outside the window

    def test_a_wider_window_admits_the_day_eight_record_and_the_day_twelve_failure(self):
        lines = self._escapes(since_days=9)
        self.assertIn("window=9d merged_defects=3 ", lines[0])
        lines = self._escapes(since_days=14)
        self.assertIn("merged_defects=3", lines[0])
        self.assertIn("nonflake_merge_group_failures=2", lines[0])

    def test_without_known_flakes_the_flake_counts(self):
        lines = self._escapes(known_flakes=None)
        self.assertIn("nonflake_merge_group_failures=2", lines[0])

    def test_a_record_for_a_pr_that_never_merged_is_not_a_merged_defect(self):
        self._write_records(self.records + [rec(pr=799, defect_id="UNMERGED", recorded_utc=dl.fmt_utc(
            dl.parse_utc(NOW) - 86400))])
        lines = self._escapes()
        self.assertIn("merged_defects=2", lines[0])
        self.assertNotIn("UNMERGED", "\n".join(lines))

    def test_same_test_id_on_two_prs_is_one_repeat_failure(self):
        shared = "t.py::test_shared"
        self._write_records([
            rec(pr=701, defect_id="A", recorded_utc=dl.fmt_utc(dl.parse_utc(NOW) - 2 * 86400),
                regression_test=shared, claim="alpha"),
            rec(pr=702, defect_id="B", recorded_utc=dl.fmt_utc(dl.parse_utc(NOW) - 3 * 86400),
                regression_test=shared, claim="beta")])
        lines = self._escapes()
        self.assertIn("repeat_failures=1", lines[0])
        self.assertTrue(any(ln.startswith("ESCAPE repeat ") and "701" in ln and "702" in ln for ln in lines), lines)

    def test_same_claim_key_on_two_prs_is_one_repeat_even_when_the_test_ids_differ(self):
        self._write_records([
            rec(pr=701, defect_id="A", recorded_utc=dl.fmt_utc(dl.parse_utc(NOW) - 2 * 86400),
                regression_test="t.py::test_a", claim="Splice  drops text."),
            rec(pr=702, defect_id="B", recorded_utc=dl.fmt_utc(dl.parse_utc(NOW) - 3 * 86400),
                regression_test="t.py::test_b", claim="splice drops text")])
        self.assertIn("repeat_failures=1", self._escapes()[0])

    def test_test_id_and_claim_both_shared_still_count_one_repeat(self):
        self._write_records([
            rec(pr=701, defect_id="A", recorded_utc=dl.fmt_utc(dl.parse_utc(NOW) - 2 * 86400)),
            rec(pr=702, defect_id="B", recorded_utc=dl.fmt_utc(dl.parse_utc(NOW) - 3 * 86400))])
        self.assertIn("repeat_failures=1", self._escapes()[0])

    def test_the_same_test_id_twice_on_one_pr_is_not_a_repeat(self):
        self._write_records([
            rec(pr=701, defect_id="A", recorded_utc=dl.fmt_utc(dl.parse_utc(NOW) - 2 * 86400)),
            rec(pr=701, defect_id="A2", recorded_utc=dl.fmt_utc(dl.parse_utc(NOW) - 2 * 86400))])
        self.assertIn("repeat_failures=0", self._escapes()[0])

    def test_a_repeat_outside_the_window_does_not_count(self):
        self._write_records([
            rec(pr=701, defect_id="A", recorded_utc=dl.fmt_utc(dl.parse_utc(NOW) - 2 * 86400)),
            rec(pr=702, defect_id="B", recorded_utc=dl.fmt_utc(dl.parse_utc(NOW) - 20 * 86400))])
        self.assertIn("repeat_failures=0", self._escapes()[0])

    def test_a_known_flake_failing_on_two_prs_is_not_a_repeat(self):
        self.events.append(_event("merge_group_failure", 1, run_id="9010", test_id="tests.test_flaky::test_sometimes",
                                  pr=702))
        self._write_log()
        self.assertIn("repeat_failures=0", self._escapes()[0])

    def test_records_whose_regression_test_is_a_known_flake_are_not_repeats(self):
        flaky = "tests.test_flaky::test_sometimes"
        self._write_records([
            rec(pr=701, defect_id="A", recorded_utc=ago(2), fixed_utc=ago(1.5), regression_test=flaky, claim="alpha"),
            rec(pr=702, defect_id="B", recorded_utc=ago(3), fixed_utc=ago(2.5), regression_test=flaky, claim="beta")])
        lines = self._escapes()
        self.assertIn("repeat_failures=0", lines[0])
        self.assertIn("merged_defects=2", lines[0])  # a flaky regression test still names a defect that landed
        self.assertIn("repeat_failures=1", self._escapes(known_flakes=None)[0])  # control: without the flake list

    def test_a_flake_record_does_not_hide_a_repeat_of_a_different_test(self):
        flaky = "tests.test_flaky::test_sometimes"
        self._write_records([
            rec(pr=701, defect_id="A", recorded_utc=ago(2), regression_test=flaky, claim="alpha"),
            rec(pr=702, defect_id="B", recorded_utc=ago(3), regression_test=flaky, claim="beta"),
            rec(pr=701, defect_id="C", recorded_utc=ago(2), regression_test="t.py::test_real", claim="gamma"),
            rec(pr=702, defect_id="D", recorded_utc=ago(3), regression_test="t.py::test_real", claim="delta")])
        self.assertIn("repeat_failures=1", self._escapes()[0])

    def test_a_defect_fixed_before_its_pr_merged_is_not_an_escape(self):
        self._write_records([rec(pr=701, defect_id="A", recorded_utc=ago(2), fixed_utc=ago(2.5))])  # merge is at ago(2)
        lines = self._escapes()
        self.assertIn("merged_defects=0", lines[0])
        self.assertIn("undetermined=0", lines[0])
        self.assertFalse([ln for ln in lines if ln.startswith("ESCAPE merged_defect")], lines)

    def test_a_fix_at_the_exact_merge_instant_is_not_after_it(self):
        self._write_records([rec(pr=701, defect_id="A", recorded_utc=ago(2), fixed_utc=ago(2))])
        self.assertIn("merged_defects=0", self._escapes()[0])

    def test_a_defect_fixed_after_the_merge_is_an_escape(self):
        self._write_records([rec(pr=701, defect_id="A", recorded_utc=ago(2), fixed_utc=ago(1.9))])
        lines = self._escapes()
        self.assertIn("merged_defects=1", lines[0])
        self.assertIn("undetermined=0", lines[0])

    def test_a_record_with_no_fix_time_is_undetermined_never_a_demonstrated_escape(self):
        self._write_records([rec(pr=701, defect_id="A", recorded_utc=ago(2)),
                             rec(pr=702, defect_id="B", recorded_utc=ago(3), fixed_utc="not a time")])
        lines = self._escapes()
        self.assertIn("merged_defects=0", lines[0])
        self.assertTrue(lines[0].endswith("undetermined=2"), lines[0])
        text = "\n".join(lines)
        self.assertIn("ESCAPE undetermined_defect A pr=701", text)
        self.assertIn("ESCAPE undetermined_defect B pr=702", text)
        self.assertNotIn("ESCAPE merged_defect", text)

    def test_a_merge_event_with_no_usable_time_makes_the_record_undetermined(self):
        self.events.append({"event": "merged", "pr": 704})
        self._write_log()
        self._write_records([rec(pr=704, defect_id="Z", recorded_utc=ago(1), fixed_utc=ago(0.5))])
        lines = self._escapes()
        self.assertIn("merged_defects=0", lines[0])
        self.assertTrue(lines[0].endswith("undetermined=1"), lines[0])

    def test_an_unmerged_pr_is_neither_a_defect_nor_undetermined(self):
        self._write_records([rec(pr=799, defect_id="U", recorded_utc=ago(1))])
        self.assertTrue(self._escapes()[0].endswith("merged_defects=0 reverts=1 nonflake_merge_group_failures=1 "
                                                    "repeat_failures=0 undetermined=0"))

    def test_a_merge_after_now_is_ignored_in_a_replay(self):
        self.events.append(_event("merged", -1, pr=704))  # one day AFTER NOW
        self._write_log()
        self._write_records([rec(pr=704, defect_id="F", recorded_utc=ago(1), fixed_utc=dl.fmt_utc(
            dl.parse_utc(NOW) + 2 * 86400))])
        replay = self._escapes()
        self.assertIn("merged_defects=0", replay[0])
        self.assertIn("undetermined=0", replay[0])  # not merged yet as of NOW: neither counted nor undetermined
        later = self._escapes(now=dl.fmt_utc(dl.parse_utc(NOW) + 3 * 86400), since_days=7)
        self.assertIn("merged_defects=1", later[0])

    def test_a_merge_at_or_before_now_still_counts(self):
        self._write_records([rec(pr=701, defect_id="A", recorded_utc=ago(2), fixed_utc=ago(1))])
        self.assertIn("merged_defects=1", self._escapes()[0])
        # a replay that ends exactly at the merge keeps it (the merge is not AFTER now); the fix is later still
        self.assertIn("merged_defects=1", self._escapes(now=ago(2), since_days=8)[0])

    def test_real_merge_group_failure_matching_a_record_test_on_another_pr_is_a_repeat(self):
        self._write_records([rec(pr=701, defect_id="A", recorded_utc=dl.fmt_utc(dl.parse_utc(NOW) - 2 * 86400),
                                 regression_test="tests.test_real::test_broken", claim="alpha")])
        self.assertIn("repeat_failures=1", self._escapes()[0])

    def test_malformed_inputs_are_noted_and_never_crash(self):
        write(os.path.join(self.recdir, "broken.json"), "{nope")
        write(os.path.join(self.recdir, "scalar.json"), "42")
        with open(self.log, "a", encoding="utf-8") as fh:
            fh.write("this is not json\n[1, 2]\n")
        lines = self._escapes()
        self.assertTrue(lines[0].startswith("ESCAPES window=7d merged_defects=2 "), lines[0])
        self.assertGreaterEqual(len([ln for ln in lines if ln.startswith("ESCAPE unreadable")]), 3)

    def test_absent_inputs_give_zero_counts(self):
        lines = dl.escapes(merged_log=os.path.join(self.dir, "none.jsonl"), records_dir=os.path.join(self.dir, "nodir"),
                           since_days=7, known_flakes=None, now=NOW)
        self.assertTrue(lines[0].startswith("ESCAPES window=7d merged_defects=0 reverts=0 "), lines[0])

    def test_cli_exits_zero_and_prints_the_summary_first(self):
        proc = _run("escapes", "--merged-log", self.log, "--records-dir", self.recdir, "--since-days", "7",
                    "--known-flakes", self.flakes, "--now", NOW)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.splitlines()[0],
                         "ESCAPES window=7d merged_defects=2 reverts=1 nonflake_merge_group_failures=1 repeat_failures=0 "
                         "undetermined=0")
        junk = _run("escapes", "--merged-log", os.path.join(self.dir, "x"), "--since-days", "seven")
        self.assertEqual(junk.returncode, 0)
        self.assertTrue(junk.stdout.startswith("ESCAPES "), junk.stdout)

    def test_reverts_from_git_counts_revert_merges_inside_the_window(self):
        repo = os.path.join(self.dir, "repo")
        os.makedirs(repo)

        def git(*a):
            subprocess.run(["git", "-C", repo, "-c", "user.name=t", "-c", "user.email=t@example.invalid",
                            "-c", "commit.gpgsign=false"] + list(a), check=True, capture_output=True)
        try:
            git("init", "-q", "-b", "master")
        except (OSError, subprocess.CalledProcessError):
            self.skipTest("git unavailable")
        write(os.path.join(repo, "a.txt"), "a")
        git("add", "a.txt")
        git("commit", "-q", "-m", "base")
        git("checkout", "-q", "-b", "side")
        write(os.path.join(repo, "b.txt"), "b")
        git("add", "b.txt")
        git("commit", "-q", "-m", "side work")
        git("checkout", "-q", "master")
        git("merge", "--no-ff", "-q", "-m", 'Revert "earlier change"', "side")
        no_log = os.path.join(self.dir, "no-log.jsonl")
        no_dir = os.path.join(self.dir, "nodir")
        lines = dl.escapes(merged_log=no_log, records_dir=no_dir, since_days=7, known_flakes=None,
                           now=dl.fmt_utc(time.time() + 60), git_repo=repo)
        self.assertIn("reverts=1", lines[0])
        self.assertEqual(len([ln for ln in lines if ln.startswith("ESCAPE revert ")]), 1, lines)
        later = dl.escapes(merged_log=no_log, records_dir=no_dir, since_days=7, known_flakes=None,
                           now=dl.fmt_utc(time.time() + 30 * 86400), git_repo=repo)
        self.assertIn("reverts=0", later[0])  # the same merge is outside a window that ended 30 days later

    # --- DEFECT-LEDGER-REVERT-SCAN-EPOCH-SINCE-1: the git prefilter must not depend on the child's local clock ---

    def _revert_repo(self, name, merge_epochs, tip_epoch=None):
        """A repo whose master carries one 'Revert "..."' --no-ff merge per epoch (committer date = the epoch),
        and, when tip_epoch is given, an ordinary commit with that committer date on top of them."""
        repo = os.path.join(self.dir, name)
        os.makedirs(repo)
        try:
            subprocess.run(["git", "-C", repo, "init", "-q", "-b", "master"], check=True, capture_output=True)
        except (OSError, subprocess.CalledProcessError):
            self.skipTest("git unavailable")
        # Built with `git fast-import` because it takes the committer date as a raw epoch: `git commit` refuses a
        # date past 2**31 on Windows git, and the merges here carry exact dates.
        stream, mark = [], [0]

        def commit(ref, epoch, message, parent=None, merge=None, files=()):
            mark[0] += 1
            body = message.encode("utf-8")
            stream.append(b"commit refs/heads/%s\nmark :%d\ncommitter t <t@example.invalid> %d +0000\ndata %d\n%s\n"
                          % (ref.encode(), mark[0], epoch, len(body), body))
            if parent:
                stream.append(b"from :%d\n" % parent)
            if merge:
                stream.append(b"merge :%d\n" % merge)
            for fname in files:
                stream.append(b"M 644 inline %s\ndata 1\nx\n" % fname.encode())
            stream.append(b"\n")
            return mark[0]
        tip = commit("master", 1700000000, "base", files=["a.txt"])
        for i, epoch in enumerate(merge_epochs):
            side = commit("side%d" % i, epoch, "side work %d" % i, parent=1, files=["s%d.txt" % i])
            tip = commit("master", epoch, 'Revert "earlier change %d"' % i, parent=tip, merge=side,
                         files=["s%d.txt" % i])
        if tip_epoch is not None:
            commit("master", tip_epoch, "tip work", parent=tip, files=["tip.txt"])
        subprocess.run(["git", "-C", repo, "fast-import", "--quiet"], input=b"".join(stream), check=True,
                       capture_output=True)
        return repo

    def _escapes_with_git_child(self, repo, now, child_env, since_days=7, reject_since_as_filter=0):
        """escapes() with `child_env` added to the git child only (and every git argv recorded).
        reject_since_as_filter=<exit code> answers any argv carrying --since-as-filter with that exit, as a git
        older than 2.37 does (129 for a usage error, 128 for a fatal one), without running it."""
        real_run = subprocess.run
        calls = []

        def run(cmd, *a, **kw):
            if cmd[:1] == ["git"]:
                calls.append(list(cmd))
                if reject_since_as_filter and any(x.startswith("--since-as-filter") for x in cmd):
                    return subprocess.CompletedProcess(cmd, reject_since_as_filter, "", "unknown option")
                kw["env"] = dict(os.environ, **child_env)
            return real_run(cmd, *a, **kw)
        with mock.patch.object(dl.subprocess, "run", run):
            lines = dl.escapes(merged_log=os.path.join(self.dir, "no-log.jsonl"), records_dir=os.path.join(self.dir, "nodir"),
                               since_days=since_days, known_flakes=None, now=now, git_repo=repo)
        return lines, [c for c in calls if "log" in c]

    @staticmethod
    def _date_args(argv):
        return [a for a in argv if a.startswith(("--since", "--until", "--after", "--before", "--max-age", "--min-age"))]

    def test_git_revert_prefilter_is_one_integer_epoch_pruning_since_three_days_before_lo(self):
        lo = dl.parse_utc("2026-12-01T01:00:00Z")
        now = dl.fmt_utc(lo + 7 * 86400)
        repo = self._revert_repo("repo-argv", [int(lo) + 3600])
        _lines, log_calls = self._escapes_with_git_child(repo, now, {})
        self.assertEqual(len(log_calls), 1, log_calls)
        self.assertEqual(self._date_args(log_calls[0]), ["--since=%d" % (int(lo) - 3 * 86400)], log_calls[0])

    def test_a_window_reaching_before_git_reads_integers_as_epochs_passes_no_git_date_and_still_scans(self):
        hi = dl.parse_utc("2026-12-08T01:00:00Z")
        repo = self._revert_repo("repo-wide", [int(hi) - 3600])
        _lines, log_calls = self._escapes_with_git_child(repo, dl.fmt_utc(hi), {})
        self.assertEqual(len(self._date_args(log_calls[0])), 1, log_calls)  # 7 d: the date is there
        wide, log_calls = self._escapes_with_git_child(repo, dl.fmt_utc(hi), {}, since_days=1e6)
        self.assertEqual(self._date_args(log_calls[0]), [], log_calls)  # 1e6 d reaches before 1973: no git date at all
        self.assertIn("reverts=1", wide[0], wide)  # a cutoff of "-86400000" would be read as 'now' and hide it

    def test_a_cutoff_git_cannot_hold_as_an_epoch_passes_no_git_date_and_still_scans(self):
        # now = 2100-01-09: lo - 3 d is past 2**31, which Windows git turns into a 64-bit garbage max-age.
        hi = int(dl.parse_utc("2100-01-09T00:00:00Z"))
        repo = self._revert_repo("repo-2100", [hi - 3600])
        lines, log_calls = self._escapes_with_git_child(repo, dl.fmt_utc(hi), {})
        self.assertEqual(self._date_args(log_calls[0]), [], log_calls)
        self.assertIn("reverts=1", lines[0], lines)

    def test_the_prefilter_epoch_is_exact_over_generated_cutoffs_against_a_fraction_oracle(self):
        # Differential: for every generated lo (both sides of 1e8 and 2**31-1 after the 3-day slack, fractional
        # seconds, negatives, far futures) the date argument must equal floor(Fraction(lo) - 3 d) when that is in
        # git's integer-epoch range and be absent otherwise. git's own reading of the argument is checked too.
        slack = 3 * 86400
        edges = [100000000, 2 ** 31 - 1]
        los = [0.0, -1.0, 1.0, 1e18]
        for e in edges:
            for d in (-2, -1, 0, 1, 2):
                for frac in (0.0, 0.25, 0.999):
                    los.append(float(e + slack + d + frac))
        rng = [1000003 * i % 4000000000 + (i % 7) / 7.0 for i in range(1, 30)]
        rng += [slack + 100000000 + 31999999 * i % 2000000000 + (i % 7) / 7.0 for i in range(1, 40)]  # inside the range
        los += [float(x) for x in rng]
        seen_with, seen_without = 0, 0
        for lo in los:
            calls = []

            def run(cmd, *a, **kw):
                calls.append(list(cmd))
                return subprocess.CompletedProcess(cmd, 0, "", "")
            with mock.patch.object(dl.subprocess, "run", run):
                dl._git_reverts("repo", lo, lo + 7 * 86400, [])
            self.assertEqual(len(calls), 1, (lo, calls))
            cutoff = math.floor(Fraction(lo) - slack)
            args = self._date_args(calls[0])
            if 100000000 <= cutoff < 2 ** 31 - 1:
                self.assertEqual(args, ["--since=%d" % cutoff], (lo, args))
                seen_with += 1
                parsed = subprocess.run(["git", "rev-parse", args[0]], capture_output=True, text=True)
                self.assertEqual(parsed.stdout.strip(), "--max-age=%d" % cutoff, (lo, parsed))
            else:
                self.assertEqual(args, [], (lo, args))
                seen_without += 1
        self.assertGreater(seen_with, 40)
        self.assertGreater(seen_without, 10)

    def test_a_git_rejecting_since_as_filter_with_any_exit_still_counts_the_revert_and_is_never_asked_for_it(self):
        # A git older than 2.37 answers --since-as-filter with exit 128 (fatal) or 129 (usage): the scan must not
        # depend on the flag at all, so the result and the argv are the same for every answer.
        lo = int(dl.parse_utc("2026-12-01T01:00:00Z"))
        repo = self._revert_repo("repo-old-git", [lo + 3600])
        for code in (0, 128, 129):
            lines, log_calls = self._escapes_with_git_child(repo, dl.fmt_utc(lo + 7 * 86400), {}, reject_since_as_filter=code)
            self.assertEqual(len(log_calls), 1, (code, log_calls))
            self.assertFalse([a for a in log_calls[0] if a.startswith("--since-as-filter")], (code, log_calls))
            self.assertIn("reverts=1", lines[0], (code, lines))
            self.assertFalse([ln for ln in lines if "unreadable git" in ln or "lacks" in ln], (code, lines))

    def _git_scan_run(self, duration, code, timeout_s):
        """_git_reverts against a fake git on a fake clock: the call lasts `duration` seconds and exits `code` (a
        call that would outlast its `timeout` raises TimeoutExpired, as subprocess.run does). Returns
        (row count, timeouts seen, notes). No sleeps."""
        timeouts, notes = [], []
        lo = dl.parse_utc("2026-12-01T01:00:00Z")
        stdout = "a" * 40 + "\x1f%d\x1fRevert \"x\"\x1f\x1e" % int(lo + 3600)

        def run(cmd, *a, **kw):
            timeouts.append(kw["timeout"])
            if duration > kw["timeout"]:
                raise subprocess.TimeoutExpired(cmd, kw["timeout"])
            return subprocess.CompletedProcess(cmd, code, stdout if code == 0 else "", "")
        with mock.patch.object(dl.subprocess, "run", run), mock.patch.object(dl, "GIT_TIMEOUT_S", timeout_s):
            found = dl._git_reverts("repo", lo, lo + 7 * 86400, notes)
        return len(found), timeouts, notes

    def test_the_git_scan_makes_one_call_with_the_whole_budget_swept_over_duration_budget_and_exit_code(self):
        # TIMING SWEEP: budget {5, 30, 120} s x the walk lasting 0, T/4, T/2, T-1, T-0.001, T, T+0.001, T+1, 1.5T s
        # x exit code {0, 128, 129}. A walk that finishes inside the budget is counted whatever its length (the
        # 20 s / 10 s split of the first attempt lost the 11 s walk); one call only, so no later attempt can see a
        # stale relative timeout or accept late output.
        points = 0
        for budget in (5, 30, 120):
            for duration in (0, budget / 4.0, budget / 2.0, budget - 1, budget - 0.001, budget, budget + 0.001, budget + 1, budget * 1.5):
                for code in (0, 128, 129):
                    rows, timeouts, notes = self._git_scan_run(duration, code, budget)
                    points += 1
                    where = (budget, duration, code, timeouts, notes)
                    self.assertEqual(timeouts, [budget], where)
                    if duration > budget:
                        self.assertEqual((rows, notes), (0, ["ESCAPE unreadable git TimeoutExpired"]), where)
                    elif code == 0:
                        self.assertEqual((rows, notes), (1, []), where)
                    else:
                        self.assertEqual((rows, notes), (0, ["ESCAPE unreadable git exit=%d" % code]), where)
        self.assertEqual(points, 81)

    def test_the_prefilter_cutoff_is_never_later_than_the_bare_date_the_old_scan_passed(self):
        # Oracle: git's own reading (rev-parse --since=<bare date>) of the date fork/master passed, in the same child
        # TZ and wall clock. Our epoch may be earlier (a wider prefilter), never later, or a skewed tip dated
        # between the two would prune a revert the old scan reached. TZ west of, at and east of UTC, every hour.
        wall0 = int(dl.parse_utc("2026-12-08T00:00:00Z"))
        points = 0
        for lo_text in ("2026-12-01T01:00:00Z", "2026-12-01T13:00:00Z", "2026-12-01T23:59:59Z"):
            lo = dl.parse_utc(lo_text)
            repo = self._revert_repo("repo-oracle-%d" % int(lo), [int(lo) + 60])
            bare = dl.fmt_utc(lo - 86400)[:10]
            for tz in ("CST6", "UTC0", "JST-9", "NZDT-13", "LINT-14"):
                for hour in range(24):
                    child_env = {"TZ": tz, "GIT_TEST_DATE_NOW": str(wall0 + hour * 3600 + 1234)}
                    old = subprocess.run(["git", "rev-parse", "--since=%s" % bare], capture_output=True, text=True,
                                         env=dict(os.environ, **child_env)).stdout.strip()
                    self.assertTrue(old.startswith("--max-age="), (bare, tz, hour, old))
                    _lines, log_calls = self._escapes_with_git_child(repo, dl.fmt_utc(lo + 7 * 86400), child_env)
                    ours = int(self._date_args(log_calls[0])[0].split("=", 1)[1])
                    points += 1
                    self.assertLessEqual(ours, int(old.split("=", 1)[1]), (lo_text, tz, hour, ours, old))
        self.assertEqual(points, 3 * 5 * 24)

    def test_a_tip_dated_before_the_old_cutoff_but_after_the_bare_date_does_not_hide_the_revert_behind_it(self):
        # lo = 12-01T13:00Z; the old scan's bare date 2026-11-30 opened at 11-30T00:00Z on a UTC host at 00:00; the tip
        # is 11-30T06:00Z (7 h before lo - 1 d) and its parent is the revert. Any git answer to --since-as-filter
        # (the flag is never sent) leaves the same result.
        lo = int(dl.parse_utc("2026-12-01T13:00:00Z"))
        hi = lo + 7 * 86400
        repo = self._revert_repo("repo-skew", [lo + 3600], tip_epoch=lo - 86400 - 7 * 3600)
        child_env = {"TZ": "UTC0", "GIT_TEST_DATE_NOW": str(int(dl.parse_utc("2026-12-08T00:00:00Z")))}
        for code in (0, 129):
            lines, log_calls = self._escapes_with_git_child(repo, dl.fmt_utc(hi), child_env, reject_since_as_filter=code)
            self.assertEqual(len(log_calls), 1, (code, log_calls))
            self.assertIn("reverts=1", lines[0], (code, lines))

    def test_replay_on_a_utc_minus_6_host_after_18_local_finds_a_revert_between_lo_and_the_local_opening(self):
        # lo = 01:00Z; the child's wall clock reads 21:00 local (CST6) = 03:00Z, so a bare date resolves to
        # local 21:00 on 2026-11-30 = 2026-12-01T03:00Z, after lo. The revert at 02:00Z sits between the two.
        lo = dl.parse_utc("2026-12-01T01:00:00Z")
        now = dl.fmt_utc(lo + 7 * 86400)
        repo = self._revert_repo("repo-replay", [int(lo) + 3600])
        child_env = {"TZ": "CST6", "GIT_TEST_DATE_NOW": str(int(dl.parse_utc("2026-12-08T03:00:00Z")))}
        lines, _calls = self._escapes_with_git_child(repo, now, child_env)
        self.assertIn("reverts=1", lines[0], lines)
        self.assertEqual(len([ln for ln in lines if ln.startswith("ESCAPE revert ")]), 1, lines)

    def test_revert_scan_is_independent_of_the_child_time_zone_and_time_of_day(self):
        # Sweep: child TZ (west of, at and east of UTC) x child wall-clock hour (every hour of the day) x lo early
        # and late in its UTC day. A revert exactly at lo and one exactly at hi are both inside the inclusive window.
        wall0 = int(dl.parse_utc("2026-12-08T00:00:00Z"))
        points = 0
        for lo_text in ("2026-12-01T01:00:00Z", "2026-12-01T13:00:00Z"):
            lo = int(dl.parse_utc(lo_text))
            hi = lo + 7 * 86400
            repo = self._revert_repo("repo-sweep-%d" % lo, [lo, hi])
            for tz in ("CST6", "UTC0", "JST-9", "NZDT-13"):
                for hour in range(24):
                    child_env = {"TZ": tz, "GIT_TEST_DATE_NOW": str(wall0 + hour * 3600 + 1234)}
                    lines, _calls = self._escapes_with_git_child(repo, dl.fmt_utc(hi), child_env)
                    points += 1
                    self.assertIn("reverts=2", lines[0], (lo_text, tz, hour, lines))
        self.assertEqual(points, 2 * 4 * 24)


if __name__ == "__main__":
    unittest.main()
