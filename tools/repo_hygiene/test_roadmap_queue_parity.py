"""Hosted-CI-safe half of plan step 0.18's parity check.

Asserts `docs/roadmap.md` (the tracked product-backlog view) keeps the shape that
`tools/coordination/render_roadmap.py` gives it - NEVER against `.claude-state/queue.json`
or `card-queue.json`, which are gitignored and absent from every hosted checkout
(O97/O106). Freshness against the board's card-queue.json is `render_roadmap.py --check`,
a manual tool that no hub job or CI job runs: the hub re-renders an untracked live copy hourly
and a drift detector may file a refresh card (ROADMAP-RENDER-CHECK-CI-1; never twice in 7 days), or none when a row of the render will
not parse (for example the capped owner summary row). Until
ROADMAP-REFRESH-FROM-CARD-QUEUE-1 the roadmap mirrored the
procedure files at `docs/lane-prompts/v2/`; it no longer does, and those checks are gone.

Also unit-tests `check_roadmap_queue_parity.check_queue`'s LOGIC directly, against
fixture queue data written to a temp file — never the real gitignored queue.json, which
cannot be content-addressed to a reviewed sha (sol's PR #79 round-2 review, BLOCKER: the
claimed 6-test acceptance suite never imported or exercised `check_queue`,
`procedureSha256`, or `min_count` at all, so reverting the round-2 fix would have left
this suite green). Each fixture below reproduces one of sol's own round-1/round-2
findings by construction.

`tools/coordination/check_roadmap_queue_parity.py` is the other half: it validates the
REAL `queue.json` and is local-only by necessity; this suite tests its function in
isolation instead.
"""

from __future__ import annotations

import hashlib
import importlib.util
import json
import re
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
ROADMAP_PATH = REPO_ROOT / "docs" / "roadmap.md"
CHECKER_PATH = REPO_ROOT / "tools" / "coordination" / "check_roadmap_queue_parity.py"

# OWNER-ASK-PARK-GUARD-1: an owner ask of another kind is on the table too, its kind cell reading "<kind> (owner)".
# (r2, adversary advisory A4 on 8ba4f8ab) any owner kind cell counts, a blank kind included ("|  (owner) |"): the cell only has to end in "(owner)".
# (r10, advisory A4) the gaps between cells are spaces or tabs only: `\s` also matched a newline, so a row broken between cells still read as a row.
# (r11, sol r10 hardening) the card cell is `[^\s|]+`, one pipe-free token as the renderer's loader requires: `\S+` read "OWNER|EXTRA" as a card.
# (r10 adversary advisories A1, pass 2 A2) the owner kind is the renderer's KIND_RX ([A-Za-z0-9][A-Za-z0-9 _.-]{0,39}, or blank) then " (owner)": `[^|\n]` also matched U+2028 and U+0085.
ROADMAP_ROW_RX = re.compile(r"^\|[ \t]*\d+[ \t]*\|[ \t]*([^\s|]+)[ \t]*\|[ \t]*(product|playback|(?:[A-Za-z0-9][A-Za-z0-9 _.-]{0,39})?[ ]\(owner\))[ \t]*\|", re.MULTILINE)
GENERATED_FROM_RX = re.compile(r"^generated_from: \d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ$", re.MULTILINE)
# docs/22 working tier is 25000 soft; the rendered roadmap grows with the open backlog.
ROADMAP_BUDGET_BYTES = 20000
# ROADMAP-RENDER-PARKED-SPLIT-1: the "Parked with reason" section is rendered to its own file (render_roadmap.py --parked-out), held to
# the docs/22 working-tier soft cap; the renderer cuts park notes to fit it and never drops a row.
PARKED_PATH = REPO_ROOT / "docs" / "roadmap-parked.md"
PARKED_BUDGET_BYTES = 25000
PARKED_LINK = "[roadmap-parked.md](roadmap-parked.md)"
PARKED_HEADING_LINE = "\n## Parked with reason\n"
SPLIT_GENERATED_FROM_RX = re.compile(r"^generated_from: (\S+(?: \S+)?)$", re.MULTILINE)


def _read_lf(path: Path) -> str:
    """The file's text as the renderer compares it (r3 pass 5 A8): UTF-8, CRLF read as LF and nothing else, so a bare CR stays a CR.
    read_text's universal newlines turned a bare CR into LF, and the digest then matched a file the renderer calls stale."""
    return path.read_bytes().decode("utf-8").replace("\r\n", "\n")
# (r3 A8, A9) the whole parked section of docs/roadmap.md: one pointer line carrying the sha256 of docs/roadmap-parked.md's LF text
POINTER_RX = re.compile(r"\nListed in " + re.escape(PARKED_LINK) + r", rendered from the same `card-queue\.json` snapshot in the same "
                        r"run \(sha256 ([0-9a-f]{64})\)\.\n")


def _roadmap_rows() -> list[tuple[str, str]]:
    """(card_id, kind) for every open-card row in the roadmap table."""
    text = ROADMAP_PATH.read_text(encoding="utf-8")
    return ROADMAP_ROW_RX.findall(text)


def _load_checker_module():
    spec = importlib.util.spec_from_file_location(
        "check_roadmap_queue_parity", CHECKER_PATH
    )
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class RoadmapQueueParityTests(unittest.TestCase):
    def test_no_case_references_the_gitignored_queue(self) -> None:
        """Any mention of the gitignored queue must be disclaimed as non-hosted, somewhere in the file."""
        text = ROADMAP_PATH.read_text(encoding="utf-8")
        for forbidden in (".claude-state", "queue.json"):
            if forbidden in text:
                self.assertIn(
                    "gitignored",
                    text,
                    f"roadmap.md references {forbidden!r} without disclaiming it as gitignored/non-hosted",
                )

    def test_roadmap_size_budget(self) -> None:
        self.assertLessEqual(
            ROADMAP_PATH.stat().st_size,
            ROADMAP_BUDGET_BYTES,
            "docs/roadmap.md is over budget; shorten the parked notes or split the parked section out",
        )

    def test_roadmap_is_rendered_from_the_card_queue(self) -> None:
        text = ROADMAP_PATH.read_text(encoding="utf-8")
        self.assertEqual(len(GENERATED_FROM_RX.findall(text)), 1, "exactly one generated_from: line")
        self.assertIn("tools/coordination/render_roadmap.py", text)
        for heading in ("## Open product and playback cards", "## Drain", "## Parked with reason"):
            self.assertIn(heading, text)

    def test_parked_file_size_budget(self) -> None:
        # (r3 pass 5 A9) the renderer's measure: the file as a CRLF checkout has it, on every host (st_size is LF on a Linux runner)
        self.assertLessEqual(
            len(_read_lf(PARKED_PATH).replace("\n", "\r\n").encode("utf-8")),
            PARKED_BUDGET_BYTES,
            "docs/roadmap-parked.md is over budget even at the renderer's narrowest note width; the parked backlog needs a new split",
        )

    def test_parked_section_is_its_own_file_rendered_in_the_same_run(self) -> None:
        """The roadmap points at the parked file and carries the sha256 of its text, so a one-sided re-render, or a pair mixed from two
        renders with the same generated_from second, is caught (ROADMAP-RENDER-PARKED-SPLIT-1 r3 A9)."""
        self.assert_split_pair(_read_lf(ROADMAP_PATH), _read_lf(PARKED_PATH))

    def assert_split_pair(self, text: str, parked: str) -> None:
        """(r3 A8) The heading is located as its physical line, never as a substring (a scope note may hold the words), and the main
        file's parked section is exactly the pointer line: no row, signed priority or not, can stay behind it."""
        self.assertEqual(text.count(PARKED_HEADING_LINE), 1, "docs/roadmap.md must hold the parked heading line exactly once")
        tail = text.split(PARKED_HEADING_LINE, 1)[1]
        self.assertNotRegex(tail, r"(?m)^- [A-Za-z0-9][A-Za-z0-9._-]* \(P-?\d+",
                            "a parked row is left in docs/roadmap.md: render with --parked-out docs/roadmap-parked.md")
        pointer = POINTER_RX.fullmatch(tail)
        self.assertIsNotNone(pointer, "the parked section of docs/roadmap.md must be the one pointer line, got %r" % tail[:300])
        self.assertNotIn("\r", text + parked, "a CR the renderer never writes (r3 pass 5 A8: read with _read_lf, not universal newlines)")
        self.assertEqual(pointer.group(1), hashlib.sha256(parked.encode("utf-8")).hexdigest(),
                         "docs/roadmap-parked.md is not the file rendered with docs/roadmap.md: re-render both")
        # (r3 pass 5 A10) any stamp the renderer accepts (date only, an offset, a space separator), not only the Z form
        self.assertEqual(SPLIT_GENERATED_FROM_RX.findall(parked), SPLIT_GENERATED_FROM_RX.findall(text))
        self.assertEqual(len(SPLIT_GENERATED_FROM_RX.findall(parked)), 1)
        self.assertIn("tools/coordination/render_roadmap.py", parked)
        self.assertEqual(parked.count(PARKED_HEADING_LINE), 1)
        self.assertIn("gitignored", parked)

    def test_r3_the_pair_check_reads_the_physical_heading_and_the_digest(self) -> None:
        """r3 A8, A9: in-memory pairs the committed files never hold."""
        parked = "# MLV-App parked product cards\n\ngitignored tools/coordination/render_roadmap.py\n\ngenerated_from: 2026-12-16T14:00:00Z\n\n" \
                 "## Parked with reason\n\n- PARK-1 (P1): owed\n"
        main = ("generated_from: 2026-12-16T14:00:00Z\n\n**Scope.** ## Parked with reason\n\n## Drain\n\n## Parked with reason\n\nListed in "
                "%s, rendered from the same `card-queue.json` snapshot in the same run (sha256 %s).\n" % (
                    PARKED_LINK, hashlib.sha256(parked.encode("utf-8")).hexdigest()))
        self.assert_split_pair(main, parked)   # a scope note holding the heading words is not the heading
        other = parked.replace("PARK-1", "PARK-2")   # same generated_from second, other rows
        with self.assertRaises(AssertionError):
            self.assert_split_pair(main, other)
        with self.assertRaises(AssertionError):   # a row with a signed priority left behind the pointer
            self.assert_split_pair(main + "- OWNER-1 (P-1, owner ask, done): shipped\n", parked)
        with self.assertRaises(AssertionError):
            self.assert_split_pair(main.replace("## Parked with reason\n\nListed", "## Parked with reasons\n\nListed"), parked)
        with self.assertRaises(AssertionError):   # r3 pass 5 A8: a bare CR the renderer never writes
            self.assert_split_pair(main, parked[:-1] + "\r")
        for stamp in ("2026-12-16", "2026-12-16T09:00:00-05:00", "2026-12-16 14:00:00Z"):   # r3 pass 5 A10: every accepted stamp
            with self.subTest(stamp=stamp):
                p = parked.replace("2026-12-16T14:00:00Z", stamp)
                m = main.replace("2026-12-16T14:00:00Z", stamp).replace(hashlib.sha256(parked.encode("utf-8")).hexdigest(),
                                                                       hashlib.sha256(p.encode("utf-8")).hexdigest())
                self.assert_split_pair(m, p)

    def test_r3_the_parked_budget_is_the_crlf_measure(self) -> None:
        """r3 pass 5 A9: 24499 LF bytes are 25001 CRLF bytes, over the renderer's budget; st_size on an LF checkout passed them."""
        self.assertEqual(len(("a\n" * 3).replace("\n", "\r\n").encode("utf-8")), 9)
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        path = Path(tmp.name) / "p.md"
        path.write_bytes(b"a\r\nb\rc\n")
        self.assertEqual(_read_lf(path), "a\nb\rc\n")

    def test_roadmap_states_macos_compilation_is_not_deferred(self) -> None:
        """sol r1 blocker on #670: the rendered roadmap must say compilation is NOT deferred."""
        text = ROADMAP_PATH.read_text(encoding="utf-8")
        self.assertIn("Not deferred: macOS compilation stays green", text)

    def test_every_table_row_is_a_product_or_playback_card(self) -> None:
        section = ROADMAP_PATH.read_text(encoding="utf-8").split("## Drain")[0]
        table_lines = [l for l in section.splitlines() if re.match(r"^\|\s*\d+\s*\|", l)]
        self.assertEqual(len(table_lines), len(ROADMAP_ROW_RX.findall(section)), table_lines)

    def test_the_row_regex_reads_every_owner_kind_cell_the_renderer_can_emit(self) -> None:
        """adversary pass 1 A4: a kind with a digit or underscore ('qa2', 'venue_tooling') still reads as a table row."""
        for kind in ("qa2", "venue_tooling", "hub-tooling", "CI-flake", "qa tooling"):   # pass 2 A5: a kind with a space
            line = "| 3 | OWNER-1 | %s (owner) | queued | 2026-10-22 | - |" % kind
            self.assertEqual(ROADMAP_ROW_RX.findall(line), [("OWNER-1", "%s (owner)" % kind)], kind)
        for kind in ("", " "):   # r2 advisory A4: the renderer emits '| 3 | OWNER-1 |  (owner) | ...' for a blank kind
            line = "| 3 | OWNER-1 | %s (owner) | queued | 2026-10-22 | - |" % kind
            self.assertEqual([c for c, _k in ROADMAP_ROW_RX.findall(line)], ["OWNER-1"], repr(kind))
        self.assertEqual(ROADMAP_ROW_RX.findall("| - | ... and 30 more open owner asks of another kind (card-queue.json) | - | - | - | - |"), [])

    def test_the_kind_cell_never_spans_a_line_break(self) -> None:
        """adversary pass r7 A3: a kind cell is one physical line; '[^|]' also matched a newline, so a broken row read as kind 'qa\\n(owner)'."""
        self.assertEqual(ROADMAP_ROW_RX.findall("| 3 | OWNER-1 | qa\n(owner) | queued | 2026-10-20 | - |"), [])

    def test_no_cell_gap_spans_a_line_break(self) -> None:
        """r9 advisory A4 (ROADMAP-ROW-REGEX-PHYSICAL-LINE-1): the whitespace between cells is spaces or tabs, never a newline, so a row broken after the card cell reads as no row."""
        for broken in ("| 3 | OWNER-1 |\nqa (owner) | queued | 2026-10-20 | - |",
                       "| 3 |\nOWNER-1 | product | queued | 2026-10-20 | - |",
                       "| 3\n| OWNER-1 | product | queued | 2026-10-20 | - |",
                       "|\n3 | OWNER-1 | product | queued | 2026-10-20 | - |",
                       "| 3 | OWNER-1 | product\n| queued | 2026-10-20 | - |"):
            with self.subTest(broken=broken):
                self.assertEqual(ROADMAP_ROW_RX.findall(broken), [])
        self.assertEqual(ROADMAP_ROW_RX.findall("|\t3\t|\tOWNER-1\t|\tproduct\t| queued |"), [("OWNER-1", "product")])
        for kind in ("q" * 41, "-qa", "_qa", ".qa", "qa|x"):   # pass 2 A2: a kind the renderer's KIND_RX refuses is no row
            with self.subTest(kind=kind):
                self.assertEqual(ROADMAP_ROW_RX.findall("| 3 | OWNER-1 | %s (owner) | queued | 2026-10-20 | - |" % kind), [])
        self.assertEqual(ROADMAP_ROW_RX.findall("| 3 | OWNER-1 | qa(owner) | queued | 2026-10-20 | - |"), [])   # the renderer always writes " (owner)"
        self.assertEqual([k for _c, k in ROADMAP_ROW_RX.findall("| 3 | OWNER-1 | %s (owner) | queued |" % ("q" * 40))], ["q" * 40 + " (owner)"])
        for sep in (" ", " ", "\x85", "\x0b", "\x0c", "\r"):   # adversary advisory A1: no other line break inside the kind cell
            with self.subTest(sep=repr(sep)):
                self.assertEqual(ROADMAP_ROW_RX.findall("| 3 | OWNER-1 | qa%s(owner) | queued | 2026-10-20 | - |\n" % sep), [])

    def test_r11_the_card_cell_is_one_pipe_free_token(self) -> None:
        # ROADMAP-PARITY-CARD-DELIMITER-1 (sol r10 hardening): the renderer's loader refuses a card with a pipe, so no such line is a row
        for line in ("| 3 | OWNER|EXTRA | qa (owner) | queued | 2026-10-20 | - |", "| 3 | A|B|C | product | queued | 2026-10-20 | - |"):
            with self.subTest(line=line):
                self.assertEqual(ROADMAP_ROW_RX.findall(line), [])
        self.assertEqual(ROADMAP_ROW_RX.findall("| 3 | OWNER-1 | qa (owner) | queued | 2026-10-20 | - |"), [("OWNER-1", "qa (owner)")])

    def test_no_duplicate_card_ids_on_the_roadmap(self) -> None:
        ids = [card_id for card_id, _kind in _roadmap_rows()]
        self.assertEqual(len(ids), len(set(ids)), f"duplicate card id(s) on the roadmap: {ids}")

    def test_usecase_1_is_never_listed(self) -> None:
        """USECASE-1 is a closure receipt only, never seeded as dispatchable (plan step 0.18)."""
        ids = {card_id for card_id, _kind in _roadmap_rows()}
        self.assertNotIn("USECASE-1", ids)


class CheckRoadmapQueueParityLogicTests(unittest.TestCase):
    """Unit tests for check_queue() itself, against FIXTURE queue data — never the real,
    gitignored queue.json, which cannot be content-addressed to a reviewed sha. Each
    fixture reproduces one of sol's PR #79 findings by construction, so reverting either
    round's fix fails one of these deterministically.
    """

    def setUp(self) -> None:
        self.module = _load_checker_module()
        self.tmpdir = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmpdir.cleanup)
        # A real, valid procedure file the fixtures can point at and hash correctly.
        self.procedure_path = REPO_ROOT / "docs" / "lane-prompts" / "v2" / "hub-procedure.md"
        self.procedure_rel = "docs/lane-prompts/v2/hub-procedure.md"
        self.procedure_sha256 = self.module._sha256_of(self.procedure_path)

    def _write_queue(self, items: list[dict]) -> Path:
        path = Path(self.tmpdir.name) / "queue.json"
        path.write_text(json.dumps({"items": items}), encoding="utf-8")
        return path

    def _valid_card(self, **overrides) -> dict:
        card = {
            "id": "FIXTURE-1",
            "kind": "product",
            "track": "product",
            "scope": "some/path.h",
            "procedure": self.procedure_rel,
            "procedureSha256": self.procedure_sha256,
        }
        card.update(overrides)
        return card

    def test_a_fully_valid_card_passes(self) -> None:
        ok, lines = self.module.check_queue(self._write_queue([self._valid_card()]))
        self.assertTrue(ok, lines)

    def test_zero_cards_fails_with_default_min_count(self) -> None:
        """sol round-2 finding: an empty queue must never report a vacuous OK."""
        ok, lines = self.module.check_queue(self._write_queue([]))
        self.assertFalse(ok, lines)

    def test_min_count_enforces_an_exact_floor(self) -> None:
        ok, lines = self.module.check_queue(self._write_queue([self._valid_card()]), min_count=15)
        self.assertFalse(ok, lines)
        ok15, _lines15 = self.module.check_queue(
            self._write_queue([self._valid_card(id=f"F-{i}") for i in range(15)]), min_count=15
        )
        self.assertTrue(ok15, _lines15)

    def test_missing_procedure_sha256_fails_not_skips(self) -> None:
        """sol round-1 finding: a missing hash must be a FAIL, never a silent skip."""
        card = self._valid_card()
        del card["procedureSha256"]
        ok, lines = self.module.check_queue(self._write_queue([card]))
        self.assertFalse(ok, lines)
        self.assertTrue(any("procedureSha256 missing" in line for line in lines), lines)

    def test_track_not_equal_kind_fails(self) -> None:
        ok, lines = self.module.check_queue(self._write_queue([self._valid_card(track="playback")]))
        self.assertFalse(ok, lines)

    def test_empty_scope_fails(self) -> None:
        ok, lines = self.module.check_queue(self._write_queue([self._valid_card(scope="")]))
        self.assertFalse(ok, lines)

    def test_stale_procedure_sha256_fails(self) -> None:
        ok, lines = self.module.check_queue(self._write_queue([self._valid_card(procedureSha256="0" * 64)]))
        self.assertFalse(ok, lines)
        self.assertTrue(any("stale" in line for line in lines), lines)

    def test_missing_procedure_file_fails(self) -> None:
        ok, lines = self.module.check_queue(
            self._write_queue([self._valid_card(procedure="docs/lane-prompts/v2/does-not-exist.md")])
        )
        self.assertFalse(ok, lines)

    def test_a_non_product_playback_kind_is_ignored(self) -> None:
        """A factory/UNSET-kind item is out of scope for this checker entirely."""
        ok, lines = self.module.check_queue(
            self._write_queue([{"id": "OTHER", "kind": "factory", "track": "factory"}]), min_count=0
        )
        self.assertTrue(ok, lines)
        self.assertIn("0 product/playback card(s) checked", lines[-1])


if __name__ == "__main__":
    unittest.main()
