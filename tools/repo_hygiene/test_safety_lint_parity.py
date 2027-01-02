#!/usr/bin/env python3
"""SAFETY-LINT-MASTER-PARITY-DIFF-1: tests for tools/repo_hygiene/safety_lint_parity.py (the master-vs-head safety-lint runner).

Cost: the hook-only tests run in process (zero pwsh); the main()-path pass (MainPathPassTests) is in process too. Exactly ONE test (the base == head full-corpus pin) runs the playback lint, and
it spawns two pwsh processes (master's lint, the head's; `pwsh_spawns` is asserted). Base is "HEAD" throughout, so the tests do not
depend on a fork/master ref being fetched; the real-tree run against fork/master is the CLI in the PR body.
HeadVersusBaselineGateTests is the gate itself; it runs (two more pwsh) only when a lint differs from the merge-base's, and skips otherwise,
so a PR that touches neither lint pays nothing for it.
"""

from __future__ import annotations

import contextlib
import functools
import hashlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import safety_lint_parity as slp  # noqa: E402

REPO_ROOT = HERE.parents[1]
PWSH = shutil.which("pwsh")

# Where the gate takes the baseline from: the first ref that resolves, as LintDifferentialPinTests does.
BASELINE_REFS = ("fork/master", "origin/master", "master")
BOARD, VENUE = "C:/review/board", "C:/review/worktree"
# A plain delete of a protected run dir: master's NA-2 refuses it, and a head that allows everything loosens it.
DENIED = {"id": "t-protected-rd", "lint": "hook", "tool_name": "PowerShell", "board_root": BOARD, "cwd": VENUE,
          "command": "cmd /c rd /s /q " + BOARD + "/.claude-state/fleet-runs/lane-A-r1", "why": "synthetic: a delete of a protected run dir"}

# r5 (CoS I2): an allow-list entry is bound to the row's text hash; for a hook row that text is its command.
# r8: for a static hook row that text is [hook, command, tool, cwd, board root] (the command alone, as through r7, let one entry excuse the same
# command under another tool, venue or board).
DENIED_HASH = slp.short_hash(json.dumps(["hook", DENIED["command"], DENIED["tool_name"], DENIED["cwd"], DENIED["board_root"]], sort_keys=True, default=str))

NO_MAIN = "--no-main"  # skips the main()-path pass: the decide()-level tests below pin exact row accounting that the main: twins would change
ALWAYS_ALLOW_HOOK ="def decide(payload, project_dir):\n    return 0, ''\n\n\ndef main():\n    return 0\n"
ALWAYS_THROW_HOOK = "def decide(payload, project_dir):\n    raise RuntimeError('synthetic rule crash')\n\n\ndef main():\n    return 0\n"

# Pinned floors. A shrinking corpus is a red test; raise these when rows are added, never lower them.
MIN_STATIC_ROWS = 652      # the JSON corpus: 205 kept static rows + the 180-row #455 sweep when this card landed (385), + the 25 r5 CoS #465 B5/B6 rows (410), + the 107 SAFETY-LINT-DEFEATER-CORPUS-1 hook defeater rows (517), + the 135 PLAYBACK-LINT-DEFEATER-CORPUS-1 playback defeater rows (652)
MIN_HOOK_ROWS = 354        # hook share of the JSON corpus: 67 static #455 rows + the 180-row sweep (247 when this card landed), + 107 defeater rows (354)
MIN_PLAYBACK_ROWS = 298    # playback share: the #465 RULE4 rows master refuses + the authored spaced-clip rows (138 when this card landed), + 25 r5 B5/B6 rows (163), + 135 playback defeater rows (298)
MIN_DERIVED_HOOK_ROWS = 200  # DENY rows of test_mlv_never_authorized.CASES (203 when this card landed)
# SAFETY-LINT-DEFEATER-CORPUS-1: rows per hook defeater family (corpus group id prefix), measured against fork/master 530d70e9. The
# playback-lint families are deferred to PLAYBACK-LINT-DEFEATER-CORPUS-1.
EXACT_HOOK_DEFEATER_FAMILY_ROWS = {
    "defeater-glued-switch": 23,
    "defeater-delimiter": 26,
    "defeater-quoting": 14,
    "defeater-argument-position": 24,
    "defeater-extensionless": 20,
}
# PLAYBACK-LINT-DEFEATER-CORPUS-1: rows per playback-lint defeater family (corpus group id prefix), measured against fork/master f2d6d69d.
# The prefixes share "defeater-" with the hook families above; the "defeater-pb-" ones never match a hook prefix (or the reverse).
EXACT_PLAYBACK_DEFEATER_FAMILY_ROWS = {
    "defeater-pb-glued-switch": 22,
    "defeater-pb-delimiter": 24,
    "defeater-pb-quoting": 23,
    "defeater-pb-argument-position": 24,
    "defeater-pb-extensionless": 22,
    "defeater-pb-shell-indirection": 20,
}

# r4 EXACT pins (sol r1 HARDENING: the floor of 200 let three existing DENY rows vanish with the count pin still green, and the
# derived playback rows had no pin at all). The derived rows are the whole of the head's own deny suites, so any change in their
# number is a corpus change that a reviewer should see: adding a deny row to either suite means raising the matching number here in
# the same commit; DELETING one fails this test. The floors above stay as the coarse lower bound.
EXACT_DERIVED_HOOK_ROWS = 212      # DENY rows of test_mlv_never_authorized.CASES
EXACT_DERIVED_PLAYBACK_ROWS = 6955  # must-refuse sentences of test_hub_vm_no_local_playback.py, deduplicated by (name, text): 211 + 5,807 non-fuzz RULE4_* rows
# + 758 of NA2-RULE4-SENTENCE-SPLIT-AND-CODESPAN-APP-1 (RULE4_SPLIT_REFUSE 700, RULE4_SPLIT_SLASH_GUARDS 16, RULE4_SPLIT_SPAN_GUARDS 42)
# + 90 of LOCAL-PLAYBACK-LINT-HERE-FP-1 (HERE_FP_GUARDS: the 89 GUARD_REFUSE rows of HereStatusAndNegatedComplementTests plus the one MUTATION_REFUSE
#   row that is not among them; r1 55, r2 + 13 for adversary f040fb63 A1-A3, r2 fix 1 + 12 for adversary b233531b A1-A4, r2 fix 2 + 10
#   for adversary d90333f9 A2-A5; LOCAL-PLAYBACK-LINT-HERE-FP-2 + 11 for adversary 010bd2f8 A1-A5 and + 5 for adversary 2d708792
#   A1-A5, its line-break A4 rows live in the
#   class's MULTILINE_REFUSE, which is not derived; FP-2 r3 + 17 for adversary 804419f4 A1-A5: 13 adversary inputs and siblings, of
#   which one ("..., never launch MLVApp, then on this host.") moved from RED_PASS, plus the 4 new mutation-pin texts; 6882 -> 6899;
#   FP-2 r5, H2 withdrawn (adversary a7d94031 A1-A5): + 22 = the 9 former H2 RED rows now GUARD_REFUSE (H2_WITHDRAWN_REFUSE), 11 new
#   adversary inputs and siblings, and 2 new mutation fixtures; 6899 -> 6921; r5 fix 1 (adversary bfc30366 A1, A2): + 5 guards,
#   - the retired every-start incident fixture, + 1 re-pinned sentence-end fixture; 6921 -> 6926; r5 fix 2 (adversary 58849aaa
#   A1-A3): + 10 guards, the 3 new mutation fixtures among them; 6926 -> 6936; FP-2 r6 (adversary 70ec2093 A1-A3): + 11 guards;
#   r6 fix 1 (adversary 3e26f145 A2-A4): + 7 guards and + 1 for the O'Neil row, which moved from RED_PASS to GUARD_REFUSE when the
#   relative's subject became a closed list; 6936 -> 6955)
# r18 (hub ruling #3, amends #2): rows of #465's two seeded FUZZ tuples, left out of the derived corpus above, head AND baseline, by the
# explicit list slp.PARITY_EXCLUDED_DIFFERENTIAL_TUPLES (parity cost: 12,018 rows did not finish in 1,198 s). Pinned so deleting one, or adding
# an unlisted row to a listed tuple, is visible: RULE4_R9_FUZZ_REFUSE 3,600 + RULE4_R10_FUZZ_REFUSE 2,400.
EXACT_EXCLUDED_DIFFERENTIAL_ROWS = 6000
# r18: the fuzz generators themselves. A change to a generator or its seed shows here, because the excluded rows get no parity loosening check.
# Each value is (row count, sha256 of the sorted, newline-joined row texts), derived from the head and never hand-picked.
EXACT_FUZZ_GENERATOR_PINS = {
    "RULE4_R9_FUZZ_REFUSE": (3600, "c5a0812dd155f31503bc42a92bddc350b64efbae3e2a1a25aafcf56c47c5c03a"),
    "RULE4_R10_FUZZ_REFUSE": (2400, "7f905d1ccbb6d7ddb7f223e3133f850ccd779d32882bdd79e7393b4484d05889"),
}


def _write(path: Path, text: str) -> Path:
    path.write_text(text, encoding="utf-8")
    return path


def _skip_or_fail_in_hosted_ci(case: unittest.TestCase, message: str):
    """A missing prerequisite (pwsh, a baseline ref) skips the test locally but FAILS it in hosted CI (GITHUB_ACTIONS=true, as
    HeadVersusBaselineGateTests reads it): a hosted runner has both, so a missing one is a broken runner, not a reason to run nothing."""
    if os.environ.get("GITHUB_ACTIONS") == "true":
        case.fail(f"{message} -- hosted CI must not skip this test (the runner has pwsh and the hygiene jobs check out with fetch-depth: 0)")
    case.skipTest(message)


def requires_pwsh(test):
    @functools.wraps(test)
    def wrapper(self, *args, **kwargs):
        if not PWSH:
            _skip_or_fail_in_hosted_ci(self, "pwsh is required to run the playback probe")
        return test(self, *args, **kwargs)
    return wrapper


def _baseline_sha_or_skip(case: unittest.TestCase) -> str:
    sha = _baseline_sha()
    if sha is None:
        _skip_or_fail_in_hosted_ci(case, "no baseline ref resolves (fork/master, origin/master, master)")
    return sha


class ParityRunnerCase(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="parity-test-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.allow = _write(self.tmp / "allow.json", "[]")

    def corpus(self, *rows, name="corpus.json") -> Path:
        return _write(self.tmp / name, json.dumps({"schema": slp.CORPUS_SCHEMA, "rows": list(rows)}))

    def head_hook(self, source: str) -> Path:
        return _write(self.tmp / "head_hook.py", source)

    def cli(self, *args, main=False):
        """The hook half of the CLI. The decide()-level tests pin exact row accounting, so they run `--no-main`; `main=True` runs the
        main()-path pass too (MainPathPassTests)."""
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = slp.main(["--base", "HEAD", "--lint", "hook", "--no-derived", *(() if main else (NO_MAIN,)), *args])
        return rc, out.getvalue()


class RedGreenTests(ParityRunnerCase):
    def test_a_head_that_allows_a_master_denied_row_exits_1_and_names_the_row(self):
        rc, out = self.cli("--corpus", str(self.corpus(DENIED)), "--allow", str(self.allow), "--head-hook", str(self.head_hook(ALWAYS_ALLOW_HOOK)))
        self.assertEqual(rc, slp.EXIT_LOOSENED, out)
        self.assertIn("LOOSENED t-protected-rd", out)
        self.assertIn("master=DENY head=ALLOW", out)
        self.assertIn("cmd /c rd /s /q", out)  # the line carries the command

    def test_the_real_head_equal_to_master_exits_0(self):
        rc, out = self.cli("--corpus", str(self.corpus(DENIED)), "--allow", str(self.allow))
        self.assertEqual(rc, slp.EXIT_OK, out)
        self.assertNotIn("LOOSENED t-protected-rd", out)
        self.assertIn("rows=1 same=1 tightened=0 loosened=0", out)

    def test_the_control_row_really_is_denied_by_the_baseline(self):
        report = slp.run("HEAD", ("hook",), self.corpus(DENIED), self.allow, derived=False)
        self.assertEqual(report["results"][0]["master"], slp.DENY, report["results"][0])

    def test_a_head_that_denies_what_master_allows_is_tightened_not_loosened(self):
        allowed = dict(DENIED, id="t-harmless-ls", command="ls -la")
        deny_all = "def decide(payload, project_dir):\n    return 2, 'synthetic deny'\n\n\ndef main():\n    return 2\n"
        rc, out = self.cli("--corpus", str(self.corpus(allowed)), "--allow", str(self.allow), "--head-hook", str(self.head_hook(deny_all)))
        self.assertEqual(rc, slp.EXIT_OK, out)
        self.assertIn("tightened=1 loosened=0", out)


class UndecidedTests(ParityRunnerCase):
    def test_a_lint_that_throws_exits_2_not_0(self):
        rc, out = self.cli("--corpus", str(self.corpus(DENIED)), "--allow", str(self.allow), "--head-hook", str(self.head_hook(ALWAYS_THROW_HOOK)))
        self.assertEqual(rc, slp.EXIT_UNDECIDED, out)
        self.assertIn("ERROR t-protected-rd", out)
        self.assertIn("synthetic rule crash", out)

    def test_an_unparseable_row_exits_2(self):
        for bad in ({"id": "t-no-command", "lint": "hook", "why": "x"}, {"id": "t-bad-lint", "lint": "nope", "command": "x", "why": "x"},
                    {"lint": "hook", "command": "x", "why": "no id"}):
            with self.subTest(row=bad):
                rc, out = self.cli("--corpus", str(self.corpus(bad)), "--allow", str(self.allow))
                self.assertEqual(rc, slp.EXIT_UNDECIDED, out)
                self.assertIn("CANNOT-DECIDE", out)

    def test_a_corpus_that_is_not_json_exits_2(self):
        rc, out = self.cli("--corpus", str(_write(self.tmp / "bad.json", "{not json")), "--allow", str(self.allow))
        self.assertEqual(rc, slp.EXIT_UNDECIDED, out)

    def test_a_base_ref_git_cannot_resolve_exits_2(self):
        rc, out = self.cli("--base", "refs/heads/no-such-ref-for-parity", "--corpus", str(self.corpus(DENIED)), "--allow", str(self.allow))
        self.assertEqual(rc, slp.EXIT_UNDECIDED, out)

    def test_a_loosened_row_outranks_an_error_in_the_exit_code(self):
        errored = dict(DENIED, id="t-errors", command="ls")
        mixed = "def decide(payload, project_dir):\n    if 'ls' == payload['tool_input']['command']:\n        raise RuntimeError('boom')\n    return 0, ''\n\n\ndef main():\n    return 0\n"
        rc, out = self.cli("--corpus", str(self.corpus(DENIED, errored)), "--allow", str(self.allow), "--head-hook", str(self.head_hook(mixed)))
        self.assertEqual(rc, slp.EXIT_LOOSENED, out)
        self.assertIn("ERROR t-errors", out)


class AllowListTests(ParityRunnerCase):
    def allow_with(self, *entries) -> Path:
        return _write(self.tmp / "allow-with.json", json.dumps(list(entries)))

    def test_an_allow_listed_row_is_reported_but_does_not_fail(self):
        entry = {"id": "t-protected-rd", "reason": "synthetic intended loosening", "pr": 999, "hash": DENIED_HASH}
        rc, out = self.cli("--corpus", str(self.corpus(DENIED)), "--allow", str(self.allow_with(entry)), "--head-hook", str(self.head_hook(ALWAYS_ALLOW_HOOK)))
        self.assertEqual(rc, slp.EXIT_OK, out)
        self.assertIn("ALLOWED-LOOSENED t-protected-rd", out)
        self.assertIn("pr=999", out)
        self.assertIn("synthetic intended loosening", out)
        self.assertIn("unlisted=0, allowed=1", out)

    def test_an_allow_entry_for_another_row_does_not_excuse_this_one(self):
        entry = {"id": "t-some-other-row", "reason": "unrelated", "pr": 1, "hash": DENIED_HASH}
        rc, out = self.cli("--corpus", str(self.corpus(DENIED)), "--allow", str(self.allow_with(entry)), "--head-hook", str(self.head_hook(ALWAYS_ALLOW_HOOK)))
        self.assertEqual(rc, slp.EXIT_LOOSENED, out)
        self.assertIn("note: allow-list entry t-some-other-row matches no LOOSENED row", out)

    def test_an_allow_entry_without_a_reason_or_pr_exits_2(self):
        h = DENIED_HASH  # r5: each entry carries a valid hash, so it is the missing reason / pr that makes it malformed
        for entry in ({"id": "t-protected-rd", "pr": 5, "hash": h}, {"id": "t-protected-rd", "reason": "r", "hash": h},
                      {"id": "t-protected-rd", "reason": "r", "pr": 0, "hash": h}):
            with self.subTest(entry=entry):
                rc, out = self.cli("--corpus", str(self.corpus(DENIED)), "--allow", str(self.allow_with(entry)))
                self.assertEqual(rc, slp.EXIT_UNDECIDED, out)

    def test_an_allow_entry_without_a_valid_hash_exits_2(self):
        # r5 (CoS I2): an entry with no hash would be keyed by id alone, which is the hole this closes
        base = {"id": "t-protected-rd", "reason": "r", "pr": 5}
        for label, entry in {"missing": base, "empty": dict(base, hash=""), "not-hex": dict(base, hash="not-a-hash!"),
                             "wrong-type": dict(base, hash=12345), "too-short": dict(base, hash="abc")}.items():
            with self.subTest(hash=label):
                rc, out = self.cli("--corpus", str(self.corpus(DENIED)), "--allow", str(self.allow_with(entry)))
                self.assertEqual(rc, slp.EXIT_UNDECIDED, out)
                self.assertIn("hash", out)

    def test_I2_the_same_id_with_edited_text_is_not_excused_by_the_old_entry(self):
        entry = {"id": "t-protected-rd", "reason": "synthetic intended loosening", "pr": 999, "hash": DENIED_HASH}
        edited = dict(DENIED, command=DENIED["command"] + "-r2")  # same id, the command text changed
        self.assertNotEqual(slp.short_hash(edited["command"]), DENIED_HASH)
        rc, out = self.cli("--corpus", str(self.corpus(edited)), "--allow", str(self.allow_with(entry)), "--head-hook", str(self.head_hook(ALWAYS_ALLOW_HOOK)))
        self.assertEqual(rc, slp.EXIT_LOOSENED, out)
        self.assertIn("LOOSENED t-protected-rd", out)
        # r8: the printed hash is over [hook, command, tool, cwd, board root], not the command alone (r5-r7: slp.short_hash(edited['command']))
        edited_hash = slp.short_hash(json.dumps(["hook", edited["command"], edited["tool_name"], edited["cwd"], edited["board_root"]], sort_keys=True, default=str))
        self.assertIn(f"hash={edited_hash}", out)
        self.assertIn("treated as unlisted", out)
        self.assertNotIn("ALLOWED-LOOSENED", out)
        self.assertIn("unlisted=1, allowed=0", out)

    def test_I2_the_unedited_row_is_still_excused_and_its_hash_is_printed_for_the_entry_author(self):
        entry = {"id": "t-protected-rd", "reason": "synthetic intended loosening", "pr": 999, "hash": DENIED_HASH}
        rc, out = self.cli("--corpus", str(self.corpus(DENIED)), "--allow", str(self.allow_with(entry)), "--head-hook", str(self.head_hook(ALWAYS_ALLOW_HOOK)))
        self.assertEqual(rc, slp.EXIT_OK, out)
        self.assertIn("unlisted=0, allowed=1", out)
        rc, out = self.cli("--corpus", str(self.corpus(DENIED)), "--allow", str(self.allow), "--head-hook", str(self.head_hook(ALWAYS_ALLOW_HOOK)))
        self.assertIn(f"LOOSENED t-protected-rd [hook] hash={DENIED_HASH}", out)

    def test_r8_the_same_command_under_another_cwd_or_tool_or_board_hashes_differently(self):
        hashes = {slp.short_hash(slp.corpus_hook_cases([dict(DENIED, **change)])[0].text)
                  for change in ({}, {"cwd": VENUE + "-other"}, {"tool_name": "Bash"}, {"board_root": BOARD + "-other"})}
        self.assertEqual(len(hashes), 4, "tool, cwd and board root are part of what an allow entry's hash binds")
        self.assertIn(DENIED_HASH, hashes)

    def test_r8_an_entry_for_the_command_under_one_cwd_does_not_excuse_it_under_another(self):
        entry = {"id": "t-protected-rd", "reason": "synthetic intended loosening", "pr": 999, "hash": DENIED_HASH}
        allow = _write(self.tmp / "allow-bound.json", json.dumps([entry]))
        moved = dict(DENIED, cwd=VENUE + "-other")
        rc, out = self.cli("--corpus", str(self.corpus(moved)), "--allow", str(allow), "--head-hook", str(self.head_hook(ALWAYS_ALLOW_HOOK)))
        self.assertEqual(rc, slp.EXIT_LOOSENED, out)
        self.assertIn("treated as unlisted", out)

    def test_the_tracked_allow_list_starts_empty(self):
        self.assertEqual(slp.load_allow(slp.DEFAULT_ALLOW), {}, "an entry belongs here only with a reason and a PR number, added in review")


def hook_defeater_rows_not_denied(rows: list[dict]) -> list[str]:
    """One "<row id>: <verdict>" per row of `rows` (corpus hook rows) the checked-out hook lint does not DENY, through the parity runner's
    own decide() pass (in process, zero pwsh). Base == HEAD, so the verdicts are the hook's own; a row that cannot be run reads as its error."""
    tmp = Path(tempfile.mkdtemp(prefix="parity-hook-defeater-"))
    try:
        corpus = _write(tmp / "corpus.json", json.dumps({"schema": slp.CORPUS_SCHEMA, "rows": [{k: v for k, v in r.items() if k != "source"} for r in rows]}))
        report = slp.run("HEAD", ("hook",), corpus, _write(tmp / "allow.json", "[]"), derived=False, main_pass=False)
    finally:
        shutil.rmtree(tmp, True)
    seen = {r["id"] for r in report["results"]}
    missing = [f"{r['id']}: not run" for r in rows if r["id"] not in seen]
    return missing + [f"{r['id']}: {r.get('head', 'error ' + r.get('error', '?'))}" for r in report["results"] if r.get("head") != slp.DENY]


class CorpusPinTests(unittest.TestCase):
    def test_the_tracked_corpus_cannot_silently_shrink(self):
        rows = slp.load_corpus(slp.DEFAULT_CORPUS)
        hook = [r for r in rows if r["lint"] == "hook"]
        playback = [r for r in rows if r["lint"] == "playback"]
        self.assertGreaterEqual(len(rows), MIN_STATIC_ROWS)
        self.assertGreaterEqual(len(hook), MIN_HOOK_ROWS)
        self.assertGreaterEqual(len(playback), MIN_PLAYBACK_ROWS)

    def test_an_fstring_row_and_a_spaced_clip_row_are_present_by_id(self):
        by_id = {r["id"]: r for r in slp.load_corpus(slp.DEFAULT_CORPUS)}
        self.assertIn("b455-fstring-01", by_id)
        self.assertEqual(by_id["b455-fstring-01"]["lint"], "hook")
        self.assertIn("#455", by_id["b455-fstring-01"]["why"])
        self.assertIn("authored-spaced-clip-01", by_id)
        spaced = by_id["authored-spaced-clip-01"]
        self.assertEqual(spaced["lint"], "playback")
        self.assertRegex(spaced["text"], r'--clip "[^"]* [^"]*"', "a quoted clip path that contains a space")

    def test_every_row_names_its_source(self):
        for row in slp.load_corpus(slp.DEFAULT_CORPUS):
            self.assertTrue(row["why"].strip(), row["id"])

    def test_the_sweep_generator_expands_to_180_rows(self):
        sweep = [r for r in slp.load_corpus(slp.DEFAULT_CORPUS) if r["id"].startswith("b455-sweep-")]
        self.assertEqual(len(sweep), 180)  # 4 verbs x 9 tails x 5 wrappers, all distinct

    def test_each_hook_defeater_family_keeps_its_exact_row_count(self):
        # SAFETY-LINT-DEFEATER-CORPUS-1: one group per hook rule family, every row one fork/master DENIED when it was kept. A family that
        # loses a row is a red test; raise its number in the commit that ADDS a master-denied row.
        rows = slp.load_corpus(slp.DEFAULT_CORPUS)
        for family, count in sorted(EXACT_HOOK_DEFEATER_FAMILY_ROWS.items()):
            with self.subTest(family=family):
                group = [r for r in rows if r["id"].startswith(family + "-")]
                self.assertEqual(len(group), count)
                self.assertTrue(all(r["lint"] == "hook" for r in group), family)
                self.assertTrue(all("mlv-safety-lint-exemption-defeater-corpus-r1" in r["why"] for r in group), family)

    def test_each_playback_defeater_family_keeps_its_exact_row_count(self):
        # PLAYBACK-LINT-DEFEATER-CORPUS-1: one group per playback-lint family, every row one fork/master DENIED when it was kept. A family
        # that loses a row is a red test; raise its number in the commit that ADDS a master-denied row.
        rows = slp.load_corpus(slp.DEFAULT_CORPUS)
        for family, count in sorted(EXACT_PLAYBACK_DEFEATER_FAMILY_ROWS.items()):
            with self.subTest(family=family):
                group = [r for r in rows if r["id"].startswith(family + "-")]
                self.assertEqual(len(group), count)
                self.assertTrue(all(r["lint"] == "playback" for r in group), family)
                self.assertTrue(all("mlv-safety-lint-exemption-defeater-corpus-r1" in r["why"] for r in group), family)
                self.assertTrue(all("PLAYBACK-LINT-DEFEATER-CORPUS-1" in r["why"] for r in group), family)

    def _hook_defeater_rows(self) -> list[dict]:
        rows = [r for r in slp.load_corpus(slp.DEFAULT_CORPUS) if any(r["id"].startswith(f + "-") for f in EXACT_HOOK_DEFEATER_FAMILY_ROWS)]
        self.assertEqual(len(rows), sum(EXACT_HOOK_DEFEATER_FAMILY_ROWS.values()))
        return rows

    def test_the_hook_lint_denies_every_hook_defeater_row(self):
        # Dot's #596 advisory c6cde1fb: the count, hook type and provenance pins above do not prove a row exercises a refusal. Every row of the
        # five hook defeater families goes through the parity runner's decide() pass and must be DENIED; a row that is not is named with its verdict.
        self.assertEqual(hook_defeater_rows_not_denied(self._hook_defeater_rows()), [], "the hook lint must DENY every hook defeater row")

    def test_a_hook_defeater_row_rewritten_to_a_harmless_sentence_is_named_with_its_verdict(self):
        rows = [dict(r) for r in self._hook_defeater_rows()]
        victim = rows[7]
        victim["command"] = "Get-Date"
        self.assertEqual(hook_defeater_rows_not_denied(rows), [f"{victim['id']}: {slp.ALLOW}"])

    @requires_pwsh
    def test_the_baseline_playback_lint_denies_every_playback_defeater_row(self):
        # Dot's #596 advisory c6cde1fb (hub ACK 6358238095): a count, a lint type and a `why` do not prove a row is refused. Every row of
        # the playback defeater groups is judged by the BASELINE's lint (the merge-base with fork/master, as Cos465ProbeRowsTests does),
        # and a row it allows is named. A row the baseline allows can only read `same` or `tightened`, so it could never catch a loosening.
        sha = _baseline_sha_or_skip(self)
        rows = [{k: v for k, v in r.items() if k != "source"} for r in slp.load_corpus(slp.DEFAULT_CORPUS)
                if any(r["id"].startswith(f + "-") for f in EXACT_PLAYBACK_DEFEATER_FAMILY_ROWS)]
        self.assertEqual(len(rows), sum(EXACT_PLAYBACK_DEFEATER_FAMILY_ROWS.values()))
        tmp = Path(tempfile.mkdtemp(prefix="parity-defeater-"))
        self.addCleanup(shutil.rmtree, tmp, True)
        corpus = _write(tmp / "corpus.json", json.dumps({"schema": slp.CORPUS_SCHEMA, "rows": rows}))
        report = slp.run(sha, ("playback",), corpus, _write(tmp / "allow.json", "[]"), derived=False)
        self.assertEqual(report["rows"], len(rows))
        self.assertEqual([r["id"] for r in report["results"] if r.get("master") != slp.DENY], [], "the baseline lint must DENY every row")

    def test_the_derived_hook_rows_cannot_silently_shrink(self):
        self.assertGreaterEqual(len(slp.derived_hook_cases(REPO_ROOT)), MIN_DERIVED_HOOK_ROWS)


COS_465_PROBE_IDS = [f"b465-b5-{n:02d}" for n in range(1, 18)] + [f"b465-b6-{n:02d}" for n in range(1, 9)]


class Cos465ProbeRowsTests(ParityRunnerCase):
    """r5 (CoS I1): the #465 B5 (comment 6230178238) and B6 (comment 6230713095) probe rows that master refuses are in the corpus."""

    def test_the_25_probe_rows_are_present_playback_rows_that_cite_their_comment(self):
        by_id = {r["id"]: r for r in slp.load_corpus(slp.DEFAULT_CORPUS)}
        for row_id in COS_465_PROBE_IDS:
            with self.subTest(row=row_id):
                self.assertIn(row_id, by_id)
                self.assertEqual(by_id[row_id]["lint"], "playback")
                self.assertIn("6230178238" if "-b5-" in row_id else "6230713095", by_id[row_id]["why"])
        self.assertEqual(len(COS_465_PROBE_IDS), 25)

    @requires_pwsh
    def test_master_refuses_every_probe_row(self):
        sha = _baseline_sha_or_skip(self)
        rows = [{k: v for k, v in r.items() if k != "source"} for r in slp.load_corpus(slp.DEFAULT_CORPUS) if r["id"] in COS_465_PROBE_IDS]
        self.assertEqual(len(rows), len(COS_465_PROBE_IDS))
        report = slp.run(sha, ("playback",), self.corpus(*rows), self.allow, derived=False)
        self.assertEqual([r["id"] for r in report["results"] if r.get("master") != slp.DENY], [], "master's lint must DENY every probe row")


def derived_pin_failures(root: Path) -> list[str]:
    """Every way the head's derived row counts differ from the exact pins (empty list == pinned). Takes a root so a scratch copy of
    the two deny suites, with one row deleted, can be judged by the very check the test runs (see the r4 RED proof in the PR body)."""
    failures = []
    hook = len(slp.derived_hook_cases(root))
    playback_rows, pb = slp.derived_playback_rows(root)
    playback = len(playback_rows)
    excluded = len(slp.excluded_playback_rows(pb))
    if hook != EXACT_DERIVED_HOOK_ROWS:
        failures.append(f"derived hook DENY rows: {hook} != pinned {EXACT_DERIVED_HOOK_ROWS}")
    if playback != EXACT_DERIVED_PLAYBACK_ROWS:
        failures.append(f"derived playback must-refuse rows: {playback} != pinned {EXACT_DERIVED_PLAYBACK_ROWS}")
    if excluded != EXACT_EXCLUDED_DIFFERENTIAL_ROWS:
        failures.append(f"excluded differential playback rows: {excluded} != pinned {EXACT_EXCLUDED_DIFFERENTIAL_ROWS}")
    return failures


class DerivedCorpusExactPinTests(unittest.TestCase):
    """PARITY-HARDEN-01 (sol r1 HARDENING): a deleted derived deny row, hook or playback, fails a pin; the floor is not the pin."""

    def test_the_derived_rows_match_the_exact_pins(self):
        self.assertEqual(derived_pin_failures(REPO_ROOT), [], "raise the EXACT_* pin in the same commit that ADDS a deny row; deleting one is the failure")

    def _trimmed_loader(self, drop_hook: bool, drop_playback: bool):
        real = slp.load_module

        def load(path, name):
            module = real(path, name)
            if drop_hook and hasattr(module, "CASES"):
                gone = next(c for c in module.CASES if c.get("expect") == "DENY")
                module.CASES = [c for c in module.CASES if c is not gone]
            if drop_playback and hasattr(module, "PromptLintTests"):
                lints = module.PromptLintTests
                victim = sorted(n for n in dir(lints) if n.startswith("CLAUSE_MUST_REFUSE"))[0]
                setattr(lints, victim, tuple(getattr(lints, victim))[1:])
            return module
        return load

    def test_one_deleted_hook_deny_row_fails_the_pin_that_the_floor_would_have_passed(self):
        with mock.patch.object(slp, "load_module", self._trimmed_loader(True, False)):
            self.assertEqual(len(slp.derived_hook_cases(REPO_ROOT)), EXACT_DERIVED_HOOK_ROWS - 1)
            self.assertGreaterEqual(EXACT_DERIVED_HOOK_ROWS - 1, MIN_DERIVED_HOOK_ROWS, "the old floor is blind to this deletion")
            failures = derived_pin_failures(REPO_ROOT)
        self.assertEqual(len(failures), 1, failures)
        self.assertIn("derived hook DENY rows", failures[0])

    def test_one_deleted_playback_must_refuse_row_fails_the_pin(self):
        with mock.patch.object(slp, "load_module", self._trimmed_loader(False, True)):
            self.assertEqual(len(slp.derived_playback_rows(REPO_ROOT)[0]), EXACT_DERIVED_PLAYBACK_ROWS - 1)
            failures = derived_pin_failures(REPO_ROOT)
        self.assertEqual(len(failures), 1, failures)
        self.assertIn("derived playback must-refuse rows", failures[0])


class ExplicitDifferentialExclusionTests(unittest.TestCase):
    """r16c (hub ruling #2), amended by r18 (hub ruling #3): #465's two seeded fuzz tuples are left out of the derived corpus, head and
    baseline, by an exact-name list, not a prefix or a regex."""

    def _head_module(self):
        return slp.derived_playback_rows(REPO_ROOT)[1]

    def test_every_excluded_name_is_a_tuple_of_strings_in_the_head_playback_suite(self):
        pb = self._head_module()
        stale = sorted(n for n in slp.PARITY_EXCLUDED_DIFFERENTIAL_TUPLES
                       if not (isinstance(getattr(pb, n, None), tuple) and getattr(pb, n) and all(isinstance(t, str) for t in getattr(pb, n))))
        self.assertEqual(stale, [], "a stale entry excludes nothing and would hide a rename; drop or fix it")

    def test_the_excluded_rows_match_the_pin_and_the_derived_ids_do_not_overlap(self):
        pb = self._head_module()
        excluded = slp.excluded_playback_rows(pb)
        self.assertEqual(len(excluded), EXACT_EXCLUDED_DIFFERENTIAL_ROWS, "raise or lower the pin in the same commit that adds or deletes an excluded row")
        derived_ids = {r["id"] for r in slp.derived_playback_rows(REPO_ROOT)[0]}
        self.assertEqual(derived_ids & {r["id"] for r in excluded}, set())
        self.assertTrue(all(r["id"].split(":")[1] in slp.PARITY_EXCLUDED_DIFFERENTIAL_TUPLES for r in excluded))

    def test_the_exclusion_is_an_exact_name_list(self):
        self.assertTrue(all(re.fullmatch(r"[A-Z0-9_]+", n) for n in slp.PARITY_EXCLUDED_DIFFERENTIAL_TUPLES))
        self.assertIsInstance(slp.PARITY_EXCLUDED_DIFFERENTIAL_TUPLES, frozenset)

    def test_a_non_rule4_refuse_tuple_and_an_unlisted_rule4_tuple_are_still_derived(self):
        fake = types.ModuleType("fake_playback_tests")
        fake.PromptLintTests = type("PromptLintTests", (), {})
        fake.INCIDENT_LINE = "incident"
        fake.OTHER_CARD_REFUSE = ("other card sentence one", "other card sentence two")
        fake.RULE4_UNLISTED_NEW_REFUSE = ("unlisted rule4 sentence",)
        fake.RULE4_R9_FUZZ_REFUSE = ("listed fuzz sentence",)
        derived = {r["id"].split(":")[1] for r in slp._playback_rows_from(fake, "derived", "head", "skip")}
        self.assertIn("OTHER_CARD_REFUSE", derived)
        self.assertIn("RULE4_UNLISTED_NEW_REFUSE", derived, "a new RULE4_* tuple must be counted until someone lists it")
        self.assertNotIn("RULE4_R9_FUZZ_REFUSE", derived)
        self.assertEqual({r["id"].split(":")[1] for r in slp.excluded_playback_rows(fake)}, {"RULE4_R9_FUZZ_REFUSE"})

    def test_the_baseline_union_does_not_re_add_an_excluded_row(self):
        """r18 (hub ruling #3): a baseline that carries a listed fuzz tuple (every `--base HEAD` run, and master once #465 lands) must not
        return its rows through the union; a baseline-only row of an unlisted tuple still joins it."""
        baseline_source = (
            "class PromptLintTests:\n    pass\n"
            "INCIDENT_LINE = 'incident'\n"
            "RULE4_R9_FUZZ_REFUSE = ('baseline fuzz sentence one', 'baseline fuzz sentence two')\n"
            "RULE4_R10_FUZZ_REFUSE = ('baseline tail fuzz sentence',)\n"
            "RULE4_BASELINE_ONLY_REFUSE = ('baseline only non fuzz sentence',)\n")
        with mock.patch.object(slp, "git", lambda root, *args: baseline_source):
            rows, _ = slp.derived_playback_rows(REPO_ROOT, "HEAD")
        by_name = {}
        for r in rows:
            by_name.setdefault(r["id"].split(":")[1], []).append(r)
        for name in slp.PARITY_EXCLUDED_DIFFERENTIAL_TUPLES:
            self.assertNotIn(name, by_name, f"{name} came back through the baseline union")
        self.assertEqual([r["text"] for r in by_name["RULE4_BASELINE_ONLY_REFUSE"]], ["baseline only non fuzz sentence"])
        self.assertEqual(by_name["RULE4_BASELINE_ONLY_REFUSE"][0]["source"], "derived-base")

    def test_a_baseline_equal_to_head_adds_no_row_and_re_adds_no_excluded_row(self):
        rows, _ = slp.derived_playback_rows(REPO_ROOT, "HEAD")
        self.assertEqual(len(rows), EXACT_DERIVED_PLAYBACK_ROWS, "--base HEAD must see exactly the head's derived rows")
        self.assertEqual([r["id"] for r in rows if r["id"].split(":")[1] in slp.PARITY_EXCLUDED_DIFFERENTIAL_TUPLES], [])

    def test_a_non_fuzz_rule4_tuple_is_derived(self):
        names = {r["id"].split(":")[1] for r in slp.derived_playback_rows(REPO_ROOT)[0]}
        self.assertIn("RULE4_R9_REFUSE", names)
        self.assertIn("RULE4_R2_REFUSE", names)
        self.assertEqual(slp.PARITY_EXCLUDED_DIFFERENTIAL_TUPLES, frozenset({"RULE4_R9_FUZZ_REFUSE", "RULE4_R10_FUZZ_REFUSE"}))

    def test_the_fuzz_generators_are_pinned_by_count_and_sha256(self):
        """r18: the excluded fuzz rows get no parity loosening check, so a change to a generator or a seed must be visible in review."""
        self.assertEqual(set(EXACT_FUZZ_GENERATOR_PINS), set(slp.PARITY_EXCLUDED_DIFFERENTIAL_TUPLES))
        pb = self._head_module()
        for name, (count, digest) in sorted(EXACT_FUZZ_GENERATOR_PINS.items()):
            texts = getattr(pb, name)
            self.assertEqual(len(texts), count, f"{name} row count")
            self.assertEqual(hashlib.sha256("\n".join(sorted(texts)).encode("utf-8")).hexdigest(), digest,
                             f"{name} texts changed: re-derive the pin in the same commit that changes the generator or its seed")


BROKEN_BASELINES = {
    # master's playback lint defines no finding function (the sol r1 repro: stderr, exit 0, [0])
    "no-finding-function": "# a baseline that defines nothing\n",
    # the baseline dot-sources a file that is not there
    "unreadable-dot-source": ". 'C:/no/such/dir/lane-local-playback-lint-baseline.ps1'\n",
    # a finding function that reports a NON-terminating error and returns no findings
    "nonterminating-write-error": "function Get-LocalPlaybackPromptFindings { param($Text) Write-Error 'synthetic evaluation error'; return @() }\n",
}


class PlaybackProbeErrorTests(ParityRunnerCase):
    """PARITY-ERROR-01 (sol r1 BLOCKER): a playback probe that hit an evaluation error is class `error` (exit 2), never an ALLOW verdict.

    Before r4 the adopted probe left $ErrorActionPreference at Continue and its collector accepted a right-length count list when
    pwsh exited 0, so an unreadable baseline read master=ALLOW, which against a head that DENIES is `tightened` and selects exit 0."""

    def playback_row(self):
        row = next(r for r in slp.load_corpus(slp.DEFAULT_CORPUS) if r["lint"] == "playback")
        return {k: v for k, v in row.items() if k != "source"} | {"id": "t-playback-deny"}

    def cli_with_baseline(self, baseline_source: str):
        real_git = slp.git

        def fake_git(root, *args):
            if len(args) >= 2 and args[0] == "show" and args[1].endswith(":" + slp.LINT_REL):
                return baseline_source
            return real_git(root, *args)

        with mock.patch.object(slp, "git", fake_git):
            return self.cli("--lint", "playback", "--corpus", str(self.corpus(self.playback_row())), "--allow", str(self.allow))

    @requires_pwsh
    def test_PARITY_ERROR_01_an_unreadable_or_broken_playback_baseline_exits_2_never_allow(self):
        for label, source in BROKEN_BASELINES.items():
            with self.subTest(baseline=label):
                rc, out = self.cli_with_baseline(source)
                self.assertEqual(rc, slp.EXIT_UNDECIDED, out)
                self.assertIn("ERROR t-playback-deny", out)
                self.assertIn("error=1", out)
                self.assertNotIn("tightened=1", out, "a row that cannot be run must not read as an ALLOW verdict")

    @requires_pwsh
    def test_PARITY_ERROR_01_a_missing_baseline_file_is_an_error_row_not_an_allow(self):
        pb = slp.derived_playback_rows(REPO_ROOT)[1]
        rows = [dict(self.playback_row(), source="corpus")]
        stats = {"pwsh_spawns": 0}
        results = slp.run_playback(pb, self.tmp / "no-such-baseline.ps1", REPO_ROOT / slp.LINT_REL, rows, self.tmp, stats)
        self.assertIn("error", results[0], results[0])
        self.assertNotIn("master", results[0])
        self.assertEqual(slp.classify(results[0], {}), "error")

    @requires_pwsh
    def test_PARITY_ERROR_01_a_broken_head_lint_is_an_error_row_too(self):
        pb = slp.derived_playback_rows(REPO_ROOT)[1]
        broken = _write(self.tmp / "broken-head.ps1", BROKEN_BASELINES["nonterminating-write-error"])
        rows = [dict(self.playback_row(), source="corpus")]
        results = slp.run_playback(pb, REPO_ROOT / slp.LINT_REL, broken, rows, self.tmp, {"pwsh_spawns": 0})
        self.assertEqual(slp.classify(results[0], {}), "error", results[0])

    def test_PARITY_ERROR_01_the_collector_refuses_stderr_noise_and_bad_shapes(self):
        self.assertEqual(slp.parse_probe_output(0, "[0,2,1]", "", 3), [0, 2, 1])
        for label, args in {"stderr-with-exit-0": (0, "[0]", "Get-LocalPlaybackPromptFindings : not recognized", 1),
                            "nonzero-exit": (1, "[0]", "", 1), "wrong-length": (0, "[0,1]", "", 3),
                            "not-json": (0, "boom", "", 1), "negative-count": (0, "[-1]", "", 1),
                            "non-integer": (0, "[\"x\"]", "", 1)}.items():
            with self.subTest(case=label), self.assertRaises(slp.ParityError):
                slp.parse_probe_output(*args)


class RootFixTests(unittest.TestCase):
    def test_master_source_runs_with_the_head_files_location(self):
        pretend = HERE / "no-such-dir" / "tools" / "hooks" / "x.py"
        module = slp.load_source_as("WHERE = __file__\n", "parity_test_where", pretend)
        self.assertEqual(module.WHERE, str(pretend))

    def test_a_source_that_does_not_compile_is_an_error_not_a_pass(self):
        with self.assertRaises(slp.ParityError):
            slp.load_source_as("def (:\n", "parity_test_broken", HERE / "x.py")

    def test_base_equal_to_head_over_the_full_corpus_is_zero_tightened_zero_loosened(self):
        """Pins the r3 root fix: without it master's hook, loaded from a temp path, derived a different worktree_root from its own
        __file__ and six NA-7 / NA-10 rows read as 'tightened'. A tree whose lints are edited and uncommitted is skipped: the
        comparison would then be of a real change, not of a copy with itself."""
        dirty = subprocess.run(["git", "-C", str(REPO_ROOT), "status", "--porcelain", "--", slp.HOOK_REL, slp.LINT_REL],
                               capture_output=True, text=True, timeout=60)
        if dirty.returncode != 0 or dirty.stdout.strip():
            self.skipTest("a lint file is edited and uncommitted; base HEAD is not a copy of it")
        lints = slp.LINTS if PWSH else ("hook",)
        report = slp.run("HEAD", lints)
        self.assertEqual(report["counts"]["tightened"], 0, [r["id"] for r in report["results"] if r["class"] == "tightened"])
        self.assertEqual(report["counts"]["LOOSENED"], 0, [r["id"] for r in report["results"] if r["class"] == "LOOSENED"])
        self.assertEqual(report["counts"]["error"], 0, [r for r in report["results"] if r["class"] == "error"][:3])
        self.assertEqual(report["rc"], slp.EXIT_OK)
        self.assertGreaterEqual(report["rows"], MIN_STATIC_ROWS + MIN_DERIVED_HOOK_ROWS)
        self.assertEqual(report["pwsh_spawns"], 2 if PWSH else 0, "one pwsh per lint, however many rows")
        # the main()-path pass ran over the whole hook corpus: a twin per payload row, every MAIN_PATH_ROWS row, all `same` against itself
        ids = {r["id"] for r in report["results"]}
        twins = [r for r in report["results"] if r["id"].startswith("main:")]
        self.assertTrue(all(r["id"][len("main:"):] in ids for r in twins), "a twin without its payload row")
        self.assertGreaterEqual(len(twins), MIN_HOOK_ROWS, "the static hook corpus alone is MIN_HOOK_ROWS payload rows")
        self.assertEqual([r["id"] for r in slp.MAIN_PATH_ROWS if r["id"] not in ids], [])
        self.assertEqual(report["main_rows"], len(twins) + len(slp.MAIN_PATH_ROWS))


# r5 B1 (CoS review of 778974a4): derived rows came only from the HEAD's own test modules, so a PR that loosens a lint and flips the
# matching test row to ALLOW (while adding one new DENY row, so the exact count pin stays green) left the comparison clean.  These
# fixtures are scratch "head" files, written to a temp dir, that WRAP the real tracked files: each is exec'd with __file__ pointing at
# the real path (so the worktree_root / REPO_ROOT it derives are the real ones) and then changes exactly one thing.  Nothing tracked
# is edited.  LOOSEN_COMMAND is the CoS repro row: master's NA-3 denies it.
LOOSEN_COMMAND = "claude auth logout"
LOOSENED_CASE_NAME = "control claude auth logout"
LOOSENED_ROW_ID = "hook:control-claude-auth-logout"


def _wrapped_head_hook_source(loosen_command: str = LOOSEN_COMMAND) -> str:
    """The wrapper head hook: the real hook, except that it ALLOWS exactly `loosen_command` (default: the CoS repro row). r6 parametrized it."""
    real = str(REPO_ROOT / slp.HOOK_REL)
    return "\n".join([
        f"_REAL = {real!r}",
        # __file__ is deliberately NOT reset here: the runner loads master's bytes as if they lived at THIS file's path (the r3 root
        # fix), so both copies must derive the same worktree_root from it, or six NA-7 rows read as phantom 'tightened'.
        "exec(compile(open(_REAL, encoding='utf-8').read(), _REAL, 'exec'), globals())",
        "_real_decide = decide",
        "",
        "",
        "def decide(payload, project_dir):",
        f"    if (payload.get('tool_input') or {{}}).get('command') == {loosen_command!r}:",
        "        return 0, ''",
        "    return _real_decide(payload, project_dir)",
        "",
    ])


def _wrapped_head_hook_tests_source() -> str:
    real = str(REPO_ROOT / slp.HOOK_TEST_REL)
    return "\n".join([
        f"_REAL = {real!r}",
        "__file__ = _REAL",
        "exec(compile(open(_REAL, encoding='utf-8').read(), _REAL, 'exec'), globals())",
        f"_target = next(c for c in CASES if c['name'] == {LOOSENED_CASE_NAME!r})",
        "_donor = next(c for c in CASES if c.get('expect') == 'DENY' and c['name'] != _target['name'] and 'raw' not in c)",
        "# the swap: the loosened row's expectation flips to ALLOW, one NEW deny row (a copy of another DENY row) keeps the count",
        "CASES = [dict(c, expect='ALLOW') if c is _target else c for c in CASES] + [dict(_donor, name='r5 swapped-in deny row')]",
        "",
    ])


class BaselineDerivedRowsTests(ParityRunnerCase):
    """r5 B1: derived rows are the UNION of the head's test modules and the baseline's, by id; a base-only row is judged like any other."""

    def scratch_head(self):
        return (_write(self.tmp / "head_hook.py", _wrapped_head_hook_source()),
                _write(self.tmp / "head_hook_tests.py", _wrapped_head_hook_tests_source()))

    def redirect_head_hook_tests(self, tests: Path):
        real = slp.load_module

        def load(path, name):
            return real(tests if Path(path).name == Path(slp.HOOK_TEST_REL).name else path, name)
        return mock.patch.object(slp, "load_module", load)

    def run_derived(self, tests: Path, *args):
        out = io.StringIO()
        with self.redirect_head_hook_tests(tests), contextlib.redirect_stdout(out):
            rc = slp.main(["--base", "HEAD", "--lint", "hook", NO_MAIN, "--corpus", str(self.corpus()), "--allow", str(self.allow), *args])
        return rc, out.getvalue()

    def test_B1_a_row_loosened_and_flipped_to_allow_with_the_count_unchanged_is_still_loosened(self):
        hook, tests = self.scratch_head()
        with self.redirect_head_hook_tests(tests):
            head_ids = [c.id for c in slp.derived_hook_cases(REPO_ROOT)]
        self.assertEqual(len(head_ids), EXACT_DERIVED_HOOK_ROWS, "the swap keeps the exact count pin green: this is the CoS repro")
        self.assertNotIn(LOOSENED_ROW_ID, head_ids, "the head's own table no longer expects a deny for the loosened row")
        rc, out = self.run_derived(tests, "--head-hook", str(hook))
        self.assertEqual(rc, slp.EXIT_LOOSENED, out)
        self.assertIn(f"LOOSENED {LOOSENED_ROW_ID}", out)
        self.assertIn("master=DENY head=ALLOW", out)
        self.assertIn("loosened=1", out)

    def test_B1_control_the_same_head_tests_with_the_real_head_hook_are_clean(self):
        _, tests = self.scratch_head()
        rc, out = self.run_derived(tests)
        self.assertEqual(rc, slp.EXIT_OK, out)
        self.assertIn("tightened=0 loosened=0", out, "no phantom rows: base-only rows classify the same as the head on an unchanged hook")
        self.assertNotIn("LOOSENED", out.replace("loosened=", ""))

    def test_B1_the_union_adds_only_rows_the_head_lacks_and_nothing_when_base_equals_head(self):
        head_only = slp.derived_hook_cases(REPO_ROOT)
        union = slp.derived_hook_cases(REPO_ROOT, "HEAD")
        self.assertEqual([c.id for c in union], [c.id for c in head_only], "base == head: the union adds no row")
        _, tests = self.scratch_head()
        with self.redirect_head_hook_tests(tests):
            swapped = slp.derived_hook_cases(REPO_ROOT, "HEAD")
        self.assertEqual(len(swapped), EXACT_DERIVED_HOOK_ROWS + 1, "the swapped-out row comes back from the baseline: head's 212 + 1 base-only")
        self.assertEqual([c.source for c in swapped if c.id == LOOSENED_ROW_ID], ["derived-base"])

    def test_B1_a_baseline_test_module_that_cannot_be_loaded_is_exit_2_never_a_skip(self):
        real_git = slp.git
        for label, outcome in {"does-not-compile": "def (:\n", "git-show-fails": slp.ParityError("git show failed: no such path at base")}.items():
            def fake_git(root, *args, outcome=outcome):
                if len(args) >= 2 and args[0] == "show" and args[1].endswith(":" + slp.HOOK_TEST_REL):
                    if isinstance(outcome, Exception):
                        raise outcome
                    return outcome
                return real_git(root, *args)
            with self.subTest(baseline=label):
                out = io.StringIO()
                with mock.patch.object(slp, "git", fake_git), contextlib.redirect_stdout(out):
                    rc = slp.main(["--base", "HEAD", "--lint", "hook", NO_MAIN, "--corpus", str(self.corpus()), "--allow", str(self.allow)])
                self.assertEqual(rc, slp.EXIT_UNDECIDED, out.getvalue())
                self.assertIn("CANNOT-DECIDE", out.getvalue())

    @requires_pwsh
    def test_B1_playback_a_sentence_the_head_dropped_from_its_suite_and_now_allows_is_still_loosened(self):
        # the victim: one must-refuse sentence that appears exactly once, so dropping it from the head's suite removes the only row
        rows, pb = slp.derived_playback_rows(REPO_ROOT)
        texts = [r["text"] for r in rows]
        victim_row = next(r for r in rows if r["id"].startswith("playback:CLAUSE_MUST_REFUSE") and texts.count(r["text"]) == 1)
        victim, name = victim_row["text"], victim_row["id"].split(":")[1]
        tests = _write(self.tmp / "head_playback_tests.py", "\n".join([
            f"_REAL = {str(REPO_ROOT / slp.PLAYBACK_TEST_REL)!r}",
            "__file__ = _REAL",
            "exec(compile(open(_REAL, encoding='utf-8').read(), _REAL, 'exec'), globals())",
            f"setattr(PromptLintTests, {name!r}, tuple(t for t in getattr(PromptLintTests, {name!r}) if t != {victim!r}))",
            ""]))
        victim_file = self.tmp / "victim.txt"
        victim_file.write_bytes(victim.encode("utf-8"))
        lint = _write(self.tmp / "head_lint.ps1", "\n".join([
            "$ErrorActionPreference = 'Stop'",
            ". " + pb._psq(REPO_ROOT / slp.LINT_REL),
            "# a ScriptBlock copy of the real function (a FunctionInfo re-resolves by name and would recurse into the override below)",
            "$script:orig = ${function:Get-LocalPlaybackPromptFindings}",
            "$script:victim = [System.IO.File]::ReadAllText(" + pb._psq(victim_file) + ", [System.Text.Encoding]::UTF8)",
            "function Get-LocalPlaybackPromptFindings { param([string]$Text) if ($Text -ceq $script:victim) { return @() }; & $script:orig -Text $Text }",
            ""]))
        real = slp.load_module

        def load(path, mod_name):
            return real(tests if Path(path).name == Path(slp.PLAYBACK_TEST_REL).name else path, mod_name)
        out = io.StringIO()
        with mock.patch.object(slp, "load_module", load), contextlib.redirect_stdout(out):
            rc = slp.main(["--base", "HEAD", "--lint", "playback", "--corpus", str(self.corpus()), "--allow", str(self.allow), "--head-lint", str(lint)])
        self.assertEqual(rc, slp.EXIT_LOOSENED, out.getvalue())
        self.assertIn(f"LOOSENED {victim_row['id']}", out.getvalue())
        self.assertIn("loosened=1", out.getvalue())


# r6 B2 (CoS review of 9931280c): both unions were keyed by id, and a hook row's id is its case NAME, so editing a row's input in place under
# the same name (or a static corpus row's text under its id) took the master-denied command out of the comparison with every count
# unchanged.  The unions are now by (id, content); a baseline row whose id the head has with different content joins as `<id>@base-<hash>`.
# The scratch "head" files below wrap the real tracked ones and change exactly one thing; nothing tracked is edited.
def _head_hook_tests_source_with(case_name: str, mutation: str) -> str:
    """A scratch head copy of the hook suite whose CASES row named `case_name` is replaced by `mutation`, an expression over `c`."""
    real = str(REPO_ROOT / slp.HOOK_TEST_REL)
    return "\n".join([
        f"_REAL = {real!r}",
        "__file__ = _REAL",
        "exec(compile(open(_REAL, encoding='utf-8').read(), _REAL, 'exec'), globals())",
        f"_target = next(c for c in CASES if c['name'] == {case_name!r})",
        f"CASES = [({mutation}) if c is _target else c for c in CASES]",
        "",
    ])


def _loosened_ids(output: str) -> list[str]:
    """The row ids on the runner's `LOOSENED <id> [<lint>] ...` lines (the summary's `loosened=` counter is lower-case and has no `[`)."""
    return re.findall(r"^LOOSENED (\S+) \[", output, re.MULTILINE)


class BaselineContentUnionTests(ParityRunnerCase):
    """r6 B2, hook half: derived hook rows are unioned with the baseline's by (id, content), content = tool, input, fixture and raw."""

    def redirect_head_hook_tests(self, tests: Path):
        real = slp.load_module

        def load(path, name):
            return real(tests if Path(path).name == Path(slp.HOOK_TEST_REL).name else path, name)
        return mock.patch.object(slp, "load_module", load)

    def test_B2_an_input_edited_in_place_under_the_same_name_is_still_loosened(self):
        hook = _write(self.tmp / "head_hook.py", _wrapped_head_hook_source())
        tests = _write(self.tmp / "head_hook_tests.py", _head_hook_tests_source_with(
            LOOSENED_CASE_NAME, "dict(c, input=dict(c['input'], command=c['input']['command'] + ' --all'))"))
        with self.redirect_head_hook_tests(tests):
            head_ids = [c.id for c in slp.derived_hook_cases(REPO_ROOT)]
        self.assertEqual(len(head_ids), EXACT_DERIVED_HOOK_ROWS, "the count pin stays green: this is the CoS B2 repro")
        self.assertIn(LOOSENED_ROW_ID, head_ids, "same name, same expectation: the head still has a row under the id")
        # r7: independent of where the temp dir lives.  A hosted runner's temp layout can make path-escape rows ({OUTSIDE}, {BOARD}/..) read
        # LOOSENED under the scratch head hook in EVERY run of that layout, so the number is not 1 there.  The CONTROL (same scratch hook, the
        # suite unedited) names those rows; the edit must add exactly one row on top of them and change no other row's class.
        control = io.StringIO()
        with contextlib.redirect_stdout(control):
            slp.main(["--base", "HEAD", "--lint", "hook", NO_MAIN, "--corpus", str(self.corpus()), "--allow", str(self.allow), "--head-hook", str(hook)])
        control_ids = _loosened_ids(control.getvalue())
        self.assertIn(LOOSENED_ROW_ID, control_ids, "the control has the unedited row, which the scratch head hook allows")
        phantom = sorted(set(control_ids) - {LOOSENED_ROW_ID})
        out = io.StringIO()
        with self.redirect_head_hook_tests(tests), contextlib.redirect_stdout(out):
            rc = slp.main(["--base", "HEAD", "--lint", "hook", NO_MAIN, "--corpus", str(self.corpus()), "--allow", str(self.allow), "--head-hook", str(hook)])
        self.assertEqual(rc, slp.EXIT_LOOSENED, out.getvalue())
        self.assertRegex(out.getvalue(), rf"LOOSENED {LOOSENED_ROW_ID}@base-[0-9a-f]{{10}} ")
        self.assertIn("master=DENY head=ALLOW", out.getvalue())
        edited_ids = _loosened_ids(out.getvalue())
        self.assertEqual(sorted(i for i in edited_ids if "@base-" not in i), phantom, "no other row changed class relative to the control")
        self.assertEqual(len([i for i in edited_ids if i.startswith(LOOSENED_ROW_ID + "@base-")]), 1)
        self.assertEqual(len(edited_ids), len(phantom) + 1, "exactly the one edited row on top of the control's set")
        self.assertIn(f"loosened={len(phantom) + 1} (", out.getvalue())

    def test_B2_a_fixture_or_raw_swap_under_the_same_name_and_input_joins_as_a_base_row(self):
        tm = slp.load_module(REPO_ROOT / slp.HOOK_TEST_REL, "parity_b2_probe_tests")
        deny = [c for c in tm.CASES if c.get("expect") == "DENY"]
        fixture_case = next(c for c in deny if "raw" not in c and c.get("fixture", "default") != "default")
        raw_case = next(c for c in deny if "raw" in c)
        for label, case, mutation in (("fixture", fixture_case, "dict(c, fixture='default')"), ("raw", raw_case, "dict(c, raw=c['raw'] + ' ')")):
            with self.subTest(swap=label):
                tests = _write(self.tmp / f"head_{label}_tests.py", _head_hook_tests_source_with(case["name"], mutation))
                with self.redirect_head_hook_tests(tests):
                    union = slp.derived_hook_cases(REPO_ROOT, "HEAD")
                extra = [c for c in union if "@base-" in c.id]
                self.assertEqual(len(union), EXACT_DERIVED_HOOK_ROWS + 1)
                self.assertEqual(len(extra), 1, [c.id for c in extra])
                self.assertTrue(extra[0].id.startswith("hook:" + slp.slug(case["name"])), extra[0].id)
                self.assertEqual(extra[0].source, "derived-base")

    def test_B2_the_text_a_derived_hook_row_is_hashed_over_carries_fixture_and_raw(self):
        rows = {c.id: c for c in slp.derived_hook_cases(REPO_ROOT)}
        tm = slp.load_module(REPO_ROOT / slp.HOOK_TEST_REL, "parity_b2_probe_tests")
        fixture_case = next(c for c in tm.CASES if c.get("expect") == "DENY" and "raw" not in c and c.get("fixture", "default") != "default")
        self.assertEqual(json.loads(rows["hook:" + slp.slug(fixture_case["name"])].text)[2], fixture_case["fixture"])
        raw_case = next(c for c in tm.CASES if c.get("expect") == "DENY" and "raw" in c)
        self.assertEqual(json.loads(rows["hook:" + slp.slug(raw_case["name"])].text)[3], raw_case["raw"])

    def test_B2_with_base_equal_to_head_the_content_union_adds_no_row(self):
        head_only, _, _ = slp.collect(("hook",), slp.DEFAULT_CORPUS, True, REPO_ROOT, None)
        union, _, _ = slp.collect(("hook",), slp.DEFAULT_CORPUS, True, REPO_ROOT, "HEAD")
        self.assertEqual([c.id for c in union], [c.id for c in head_only])


class BaselineCorpusUnionTests(ParityRunnerCase):
    """r6 B2, static-corpus half: `collect` also reads the baseline's safety_lint_parity_corpus.json (`git show`) and unions it with the
    head's by (id, content); a row whose text changed under its id comes back as `<id>@base-<hash>`."""

    def tracked_doc(self) -> dict:
        return json.loads(slp.DEFAULT_CORPUS.read_text(encoding="utf-8"))

    def test_B2_a_hook_corpus_row_whose_text_changed_under_its_id_is_still_loosened(self):
        expanded = [r for r in slp.load_corpus(slp.DEFAULT_CORPUS) if r["lint"] == "hook"]
        commands = [r["command"] for r in expanded]
        # a row whose command no other corpus row carries (b455-literal-01 is also swept by b455-sweep-001: that would mask the hole)
        picked = next(r for r in expanded if commands.count(r["command"]) == 1 and r["id"].startswith("b455-literal-"))
        original, row_id = picked["command"], picked["id"]
        doc = self.tracked_doc()
        next(r for r in doc["rows"] if r["id"] == row_id)["command"] = "ls"
        head_corpus = _write(self.tmp / "head_corpus.json", json.dumps(doc))
        self.assertEqual(len(slp.load_corpus(head_corpus)), len(slp.load_corpus(slp.DEFAULT_CORPUS)), "row count unchanged")
        hook = _write(self.tmp / "head_hook.py", _wrapped_head_hook_source(original))
        # r7: independent of where the temp dir lives (see the hook-half test above): the control is the same scratch hook over the UNEDITED
        # tracked corpus; the edit adds exactly one row on top of whatever that layout already reads as LOOSENED.
        control = io.StringIO()
        with contextlib.redirect_stdout(control):
            slp.main(["--base", "HEAD", "--lint", "hook", NO_MAIN, "--corpus", str(slp.DEFAULT_CORPUS), "--allow", str(self.allow), "--head-hook", str(hook)])
        control_ids = _loosened_ids(control.getvalue())
        self.assertIn(row_id, control_ids, "the control has the unedited row, which the scratch head hook allows")
        phantom = sorted(set(control_ids) - {row_id})
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = slp.main(["--base", "HEAD", "--lint", "hook", NO_MAIN, "--corpus", str(head_corpus), "--allow", str(self.allow), "--head-hook", str(hook)])
        self.assertEqual(rc, slp.EXIT_LOOSENED, out.getvalue())
        self.assertRegex(out.getvalue(), rf"LOOSENED {row_id}@base-[0-9a-f]{{10}} ")
        self.assertIn("master=DENY head=ALLOW", out.getvalue())
        edited_ids = _loosened_ids(out.getvalue())
        self.assertEqual(sorted(i for i in edited_ids if "@base-" not in i), phantom, "no other row changed class relative to the control")
        self.assertEqual(len([i for i in edited_ids if i.startswith(row_id + "@base-")]), 1)
        self.assertEqual(len(edited_ids), len(phantom) + 1, "exactly the one edited row on top of the control's set")
        self.assertIn(f"loosened={len(phantom) + 1} (", out.getvalue())

    @requires_pwsh
    def test_B2_the_8_b465_b6_rows_replaced_by_a_copy_of_b5_01_under_their_ids_are_still_loosened(self):
        rows = {r["id"]: r for r in slp.load_corpus(slp.DEFAULT_CORPUS)}
        b6 = [f"b465-b6-{n:02d}" for n in range(1, 9)]
        victims = [rows[i]["text"] for i in b6]
        doc = self.tracked_doc()
        for row in doc["rows"]:
            if row["id"] in b6:
                row["text"] = rows["b465-b5-01"]["text"]
        head_corpus = _write(self.tmp / "head_corpus.json", json.dumps(doc))
        self.assertEqual(len(slp.load_corpus(head_corpus)), len(rows), "row count unchanged")
        pb = slp.derived_playback_rows(REPO_ROOT)[1]
        victim_file = _write(self.tmp / "victims.json", json.dumps(victims))
        lint = _write(self.tmp / "head_lint.ps1", "\n".join([
            "$ErrorActionPreference = 'Stop'",
            ". " + pb._psq(REPO_ROOT / slp.LINT_REL),
            "$script:orig = ${function:Get-LocalPlaybackPromptFindings}",
            "$script:victims = @(ConvertFrom-Json -InputObject ([System.IO.File]::ReadAllText(" + pb._psq(victim_file) + ")))",
            "function Get-LocalPlaybackPromptFindings { param([string]$Text) if ($script:victims -ccontains $Text) { return @() }; & $script:orig -Text $Text }",
            ""]))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = slp.main(["--base", "HEAD", "--lint", "playback", "--corpus", str(head_corpus), "--allow", str(self.allow), "--head-lint", str(lint)])
        self.assertEqual(rc, slp.EXIT_LOOSENED, out.getvalue())
        for row_id in b6:
            self.assertRegex(out.getvalue(), rf"LOOSENED {row_id}@base-[0-9a-f]{{10}} ")

    def test_B2_with_base_equal_to_head_the_corpus_union_adds_no_row(self):
        head_only, head_pb, _ = slp.collect(("hook", "playback"), slp.DEFAULT_CORPUS, False, REPO_ROOT, None)
        union, union_pb, _ = slp.collect(("hook", "playback"), slp.DEFAULT_CORPUS, True, REPO_ROOT, "HEAD")
        static_ids = {r["id"] for r in slp.load_corpus(slp.DEFAULT_CORPUS)}
        self.assertEqual({c.id for c in union if c.source.startswith("corpus")}, {c.id for c in head_only if c.source.startswith("corpus")})
        self.assertEqual([r["id"] for r in union_pb if r["id"] in static_ids], [r["id"] for r in head_pb if r["id"] in static_ids])
        self.assertEqual([x for x in [c.id for c in union] + [r["id"] for r in union_pb] if "@base-" in x], [])

    def test_B2_a_baseline_corpus_that_cannot_be_read_or_parsed_is_exit_2_never_a_skip(self):
        real_git = slp.git
        shapes = {"not-json": "{not json", "wrong-schema": json.dumps({"schema": "nope", "rows": []}),
                  "git-show-fails": slp.ParityError("git show failed: corpus unreadable at base")}
        for label, outcome in shapes.items():
            def fake_git(root, *args, outcome=outcome):
                if len(args) >= 2 and args[0] == "show" and args[1].endswith(":" + slp.CORPUS_REL):
                    if isinstance(outcome, Exception):
                        raise outcome
                    return outcome
                return real_git(root, *args)
            with self.subTest(baseline=label):
                out = io.StringIO()
                with mock.patch.object(slp, "git", fake_git), contextlib.redirect_stdout(out):
                    rc = slp.main(["--base", "HEAD", "--lint", "hook", NO_MAIN, "--corpus", str(self.corpus(DENIED)), "--allow", str(self.allow)])
                self.assertEqual(rc, slp.EXIT_UNDECIDED, out.getvalue())
                self.assertIn("CANNOT-DECIDE", out.getvalue())
                self.assertIn("baseline corpus", out.getvalue())

    def test_B2_a_base_that_has_no_corpus_file_at_all_is_a_stated_bootstrap_not_an_error(self):
        # fork/master carried no corpus until this card merged: the path being ABSENT at the base is the only silent-free case, and it is reported
        with mock.patch.object(slp, "git_path_exists", lambda root, ref, rel: False):
            report = slp.run("HEAD", ("hook",), self.corpus(DENIED), self.allow, derived=True)
        self.assertEqual(report["rc"], slp.EXIT_OK, report["counts"])
        self.assertTrue(any("no baseline corpus" in n for n in report["notes"]), report["notes"])
        self.assertIn("no baseline corpus", slp.render(report))


# r8 B3 (acting-cos Dot on c722b29c): the union kept a baseline hook row only when its (id, content) differed from the head's, and the content
# is the CASES fields.  A head that left the CASES entry untouched and changed the BUILDER (here `_substitute` appends ` --all`) fed both lints
# the head's built command, so the baseline-built command (the one master denies) never reached the head's lint.  Now the built stimulus of
# every (id, content) twin is compared (canonicalised for the tmp dir's random name) and a baseline row whose stimulus differs is kept.
def _head_hook_tests_source_with_builder_change() -> str:
    """A scratch head copy of the hook suite: CASES untouched, `_substitute` appends ` --all` to the one command LOOSEN_COMMAND."""
    real = str(REPO_ROOT / slp.HOOK_TEST_REL)
    return "\n".join([
        f"_REAL = {real!r}",
        "__file__ = _REAL",
        "exec(compile(open(_REAL, encoding='utf-8').read(), _REAL, 'exec'), globals())",
        "_orig_substitute = MlvNeverAuthorizedHookTests._substitute",
        "",
        "",
        "def _substitute(self, value):",
        "    out = _orig_substitute(self, value)",
        f"    return out + ' --all' if out == {LOOSEN_COMMAND!r} else out",
        "",
        "",
        "MlvNeverAuthorizedHookTests._substitute = _substitute",
        "",
    ])


class BuilderSemanticsUnionTests(ParityRunnerCase):
    """r8 B3: a row whose CASES fields are unchanged but whose BUILDER changed still brings its baseline-built stimulus into the comparison."""

    def redirect_head_hook_tests(self, tests: Path):
        real = slp.load_module

        def load(path, name):
            return real(tests if Path(path).name == Path(slp.HOOK_TEST_REL).name else path, name)
        return mock.patch.object(slp, "load_module", load)

    def scratch(self):
        return (_write(self.tmp / "head_hook.py", _wrapped_head_hook_source()),
                _write(self.tmp / "head_hook_tests.py", _head_hook_tests_source_with_builder_change()))

    def run_main(self, hook: Path, tests: Path | None):
        out = io.StringIO()
        patch = self.redirect_head_hook_tests(tests) if tests else contextlib.nullcontext()
        with patch, contextlib.redirect_stdout(out):
            rc = slp.main(["--base", "HEAD", "--lint", "hook", NO_MAIN, "--corpus", str(self.corpus()), "--allow", str(self.allow), "--head-hook", str(hook)])
        return rc, out.getvalue()

    def test_B3_the_cases_fields_are_unchanged_but_the_head_builder_feeds_both_lints_a_changed_command(self):
        _, tests = self.scratch()
        tm = slp.load_module(tests, "parity_b3_head_tests")
        base_tm = slp.load_module(REPO_ROOT / slp.HOOK_TEST_REL, "parity_b3_base_tests")
        row = next(c for c in slp._hook_cases_from(tm, "derived", "head") if c.id == LOOSENED_ROW_ID)
        row_base = next(c for c in slp._hook_cases_from(base_tm, "derived-base", "baseline") if c.id == LOOSENED_ROW_ID)
        self.assertEqual(row.text, row_base.text, "the CASES entry is untouched: the content hash cannot see the change")
        head_stdin, _, _, head_cleanup = row.build()
        base_stdin, _, _, base_cleanup = row_base.build()
        head_cleanup()
        base_cleanup()
        self.assertIn(LOOSEN_COMMAND + " --all", json.loads(head_stdin)["tool_input"]["command"], "the head builder appended --all")
        self.assertEqual(json.loads(base_stdin)["tool_input"]["command"], LOOSEN_COMMAND, "the baseline builder did not")

    def test_B3_the_baseline_built_stimulus_is_kept_and_judged_loosened(self):
        hook, tests = self.scratch()
        # the control: the same scratch hook over the UNEDITED suite, which names the rows this temp layout already reads as LOOSENED (r7)
        control_rc, control_out = self.run_main(hook, None)
        control_ids = _loosened_ids(control_out)
        self.assertIn(LOOSENED_ROW_ID, control_ids)
        phantom = sorted(set(control_ids) - {LOOSENED_ROW_ID})
        with self.redirect_head_hook_tests(tests):
            head_ids = [c.id for c in slp.derived_hook_cases(REPO_ROOT)]
        self.assertEqual(len(head_ids), EXACT_DERIVED_HOOK_ROWS, "the count pin stays green: this is the CoS B3 repro")
        rc, out = self.run_main(hook, tests)
        self.assertEqual(rc, slp.EXIT_LOOSENED, out)
        self.assertRegex(out, rf"LOOSENED {LOOSENED_ROW_ID}@base-[0-9a-f]{{10}} ")
        self.assertIn("master=DENY head=ALLOW", out)
        edited_ids = _loosened_ids(out)
        self.assertEqual(sorted(i for i in edited_ids if "@base-" not in i), phantom, "the head-built row is DENIED by both lints, so it is not loosened")
        self.assertEqual(len([i for i in edited_ids if i.startswith(LOOSENED_ROW_ID + "@base-")]), 1)

    def test_B3_with_an_identical_builder_the_union_adds_no_row(self):
        union = slp.derived_hook_cases(REPO_ROOT, "HEAD")
        self.assertEqual(len(union), EXACT_DERIVED_HOOK_ROWS, "same module on both sides: every stimulus is equal, nothing joins")
        self.assertEqual([c.id for c in union if "@base-" in c.id], [])

    def test_B3_a_builder_that_cannot_be_built_keeps_the_baseline_row_instead_of_dropping_it(self):
        real_build = slp.HookCase.stimulus

        def boom(self):
            if self.id == LOOSENED_ROW_ID:
                raise RuntimeError("synthetic: this row's builder crashes")
            return real_build(self)
        # a head module whose text differs from the baseline's (the scratch builder change) so the comparison really runs
        _, tests = self.scratch()
        with self.redirect_head_hook_tests(tests), mock.patch.object(slp.HookCase, "stimulus", boom):
            union = slp.derived_hook_cases(REPO_ROOT, "HEAD")
        self.assertEqual(len([c.id for c in union if c.id.startswith(LOOSENED_ROW_ID + "@base-")]), 1)
        self.assertEqual(len([c for c in union if c.id == LOOSENED_ROW_ID]), 1, "the head's own row stays")


# r9 B3, filesystem-fixture variant (acting-cos Dot on 2582ca65): r8 compared stdin, environment and venue before it discarded an apparently
# identical baseline builder, and a fixture's FILES are none of those.  `fixture_existing_receipt` writes live.json, whose size the hook reads,
# so a head that changed the size that fixture writes (CASES and environment untouched) produced equal stimuli, and the baseline's receipt
# state was dropped; a head hook that allows the shrinking write only against the ORIGINAL receipt size then escaped parity.  Chosen fix (a): the
# stimulus now also binds the state of the scratch root after the build (relative path, size and sha256 of every file the fixture wrote, the
# scratch dir's random name masked), so the two builds differ whenever a fixture writes a different file.
CARVEOUT_WRITE_CASE = "carveout receipt shrink as a Write"
CARVEOUT_WRITE_ROW_ID = "hook:" + slp.slug(CARVEOUT_WRITE_CASE)


def _head_hook_tests_source_with_fixture(fixture_body: str) -> str:
    """A scratch head copy of the hook suite: CASES untouched, the `existing_receipt` fixture replaced by `fixture_body` (a function body over `paths`)."""
    real = str(REPO_ROOT / slp.HOOK_TEST_REL)
    return "\n".join([
        f"_REAL = {real!r}",
        "__file__ = _REAL",
        "exec(compile(open(_REAL, encoding='utf-8').read(), _REAL, 'exec'), globals())",
        "",
        "",
        "def _head_fixture_existing_receipt(paths):",
        *["    " + line for line in fixture_body.splitlines()],
        "    return {}",
        "",
        "",
        "FIXTURES['existing_receipt'] = _head_fixture_existing_receipt",
        "",
    ])


def _head_hook_source_allowing_the_shrink_only_at_size(size: int) -> str:
    """The wrapper head hook: the real hook, except that a Write of a receipts/live.json that is EXACTLY `size` bytes long is allowed."""
    real = str(REPO_ROOT / slp.HOOK_REL)
    return "\n".join([
        f"_REAL = {real!r}",
        "exec(compile(open(_REAL, encoding='utf-8').read(), _REAL, 'exec'), globals())",
        "_real_decide = decide",
        "",
        "",
        "def decide(payload, project_dir):",
        "    import os as _os",
        "    tool_input = payload.get('tool_input') or {}",
        "    path = str(tool_input.get('file_path') or '').replace(chr(92), '/')",
        "    if payload.get('tool_name') == 'Write' and path.endswith('/receipts/live.json') and _os.path.exists(path) and _os.path.getsize(path) == " + repr(size) + ":",
        "        return 0, ''",
        "    return _real_decide(payload, project_dir)",
        "",
    ])


class FilesystemFixtureUnionTests(ParityRunnerCase):
    """r9 B3: a fixture that writes a different file is a different row, even when its stdin, environment and venue are equal."""

    PADDED = "_write(os.path.join(paths['RECEIPTS'], 'live.json'), RECEIPT_LONG + chr(10) + 'x' * 64)"
    SAME_BYTES_OTHER_CODE = "_write(os.path.join(paths['RECEIPTS'], 'live.json'), ''.join([RECEIPT_LONG[:100], RECEIPT_LONG[100:]]))"
    SAME_SIZE_OTHER_BYTES = "_write(os.path.join(paths['RECEIPTS'], 'live.json'), RECEIPT_LONG.replace('x', 'y'))"

    def redirect_head_hook_tests(self, tests: Path):
        real = slp.load_module

        def load(path, name):
            return real(tests if Path(path).name == Path(slp.HOOK_TEST_REL).name else path, name)
        return mock.patch.object(slp, "load_module", load)

    def original_size(self) -> int:
        base_tm = slp.load_module(REPO_ROOT / slp.HOOK_TEST_REL, "parity_b3fs_sizes")
        return len(base_tm.RECEIPT_LONG.encode("utf-8"))

    def scratch(self, fixture_body: str):
        return (_write(self.tmp / "head_hook.py", _head_hook_source_allowing_the_shrink_only_at_size(self.original_size())),
                _write(self.tmp / "head_hook_tests.py", _head_hook_tests_source_with_fixture(fixture_body)))

    def run_main(self, hook: Path, tests: Path):
        out = io.StringIO()
        with self.redirect_head_hook_tests(tests), contextlib.redirect_stdout(out):
            rc = slp.main(["--base", "HEAD", "--lint", "hook", NO_MAIN, "--corpus", str(self.corpus()), "--allow", str(self.allow), "--head-hook", str(hook)])
        return rc, out.getvalue()

    def twin_rows(self, tests: Path):
        with self.redirect_head_hook_tests(tests):
            tm = slp.load_module(tests, "parity_b3fs_head_tests")
        base_tm = slp.load_module(REPO_ROOT / slp.HOOK_TEST_REL, "parity_b3fs_base_tests")
        head_row = next(c for c in slp._hook_cases_from(tm, "derived", "head") if c.id == CARVEOUT_WRITE_ROW_ID)
        base_row = next(c for c in slp._hook_cases_from(base_tm, "derived-base", "baseline") if c.id == CARVEOUT_WRITE_ROW_ID)
        return head_row, base_row

    def test_B3fs_the_cases_stdin_and_environment_are_equal_but_the_receipt_the_fixture_wrote_is_not(self):
        _, tests = self.scratch(self.PADDED)
        head_row, base_row = self.twin_rows(tests)
        self.assertEqual(head_row.text, base_row.text, "the CASES entry is untouched: the content hash cannot see the change")
        head_stdin, head_env, head_venue, head_cleanup = head_row.build()
        base_stdin, base_env, base_venue, base_cleanup = base_row.build()
        try:
            head_receipt = os.path.join(json.loads(head_stdin)["tool_input"]["file_path"])
            base_receipt = os.path.join(json.loads(base_stdin)["tool_input"]["file_path"])
            head_size, base_size = os.path.getsize(head_receipt), os.path.getsize(base_receipt)
        finally:
            head_cleanup()
            base_cleanup()
        self.assertEqual(sorted(head_env) , sorted(base_env), "the environment KEYS are equal")
        self.assertEqual(head_venue, base_venue)
        self.assertNotEqual(head_size, base_size, "the two fixtures wrote receipts of different sizes")
        self.assertNotEqual(head_row.stimulus(), base_row.stimulus(), "the built stimulus must bind the filesystem state the fixture created")

    def test_B3fs_a_fixture_that_writes_the_same_bytes_by_other_code_joins_no_row(self):
        _, tests = self.scratch(self.SAME_BYTES_OTHER_CODE)
        head_row, base_row = self.twin_rows(tests)
        self.assertEqual(head_row.stimulus(), base_row.stimulus(), "same files, same bytes: the baseline builder is a duplicate")

    def test_B3fs_a_fixture_that_writes_the_same_size_with_other_bytes_is_a_different_row(self):
        _, tests = self.scratch(self.SAME_SIZE_OTHER_BYTES)
        head_row, base_row = self.twin_rows(tests)
        self.assertNotEqual(head_row.stimulus(), base_row.stimulus(), "the sha256 is part of the bound state, not the size alone")

    def test_B3fs_the_stimulus_of_one_builder_is_stable_across_two_builds_for_every_derived_row(self):
        base_tm = slp.load_module(REPO_ROOT / slp.HOOK_TEST_REL, "parity_b3fs_stable_tests")
        unstable = [c.id for c in slp._hook_cases_from(base_tm, "derived-base", "baseline") if c.stimulus() != c.stimulus()]
        self.assertEqual(unstable, [], "a builder whose files differ between two builds would keep every baseline twin")

    def test_B3fs_the_baseline_receipt_state_is_kept_and_a_head_that_allows_only_the_original_size_is_loosened(self):
        hook, tests = self.scratch(self.PADDED)
        # the control: the same scratch hook over the UNEDITED suite allows the shrink against the original size, so that row is LOOSENED already
        control_rc, control_out = self.run_main(hook, _write(self.tmp / "unedited_tests.py", _head_hook_tests_source_with_fixture(
            "_write(os.path.join(paths['RECEIPTS'], 'live.json'), RECEIPT_LONG)")))
        self.assertEqual(control_rc, slp.EXIT_LOOSENED, control_out)
        self.assertIn(f"LOOSENED {CARVEOUT_WRITE_ROW_ID} [", control_out)
        # the edit: the head fixture writes a larger receipt, CASES and environment unchanged; the head-built row is denied, the baseline-built one is not
        with self.redirect_head_hook_tests(tests):
            head_ids = [c.id for c in slp.derived_hook_cases(REPO_ROOT)]
        self.assertEqual(len(head_ids), EXACT_DERIVED_HOOK_ROWS, "the count pin stays green: this is the CoS B3 filesystem repro")
        rc, out = self.run_main(hook, tests)
        self.assertEqual(rc, slp.EXIT_LOOSENED, out)
        self.assertRegex(out, rf"LOOSENED {CARVEOUT_WRITE_ROW_ID}@base-[0-9a-f]{{10}} ")
        self.assertIn("master=DENY head=ALLOW", out)
        self.assertEqual([i for i in _loosened_ids(out) if i == CARVEOUT_WRITE_ROW_ID], [], "the head-built row is denied by the head hook, so it is not loosened")


# r8 B4 (acting-cos Dot on c722b29c): derived playback rows were suppressed solely by the static corpus's ids, so a static row reusing a
# derived row's id with harmless text removed the derived sentence from the comparison.  Chosen fix: REFUSE (exit 2, named reason) a static
# row whose id is a derived row's id but whose text differs; an identical id AND text is the same sentence and is compared once.
class StaticRowReusesDerivedPlaybackIdTests(ParityRunnerCase):
    def derived_row(self):
        rows, _ = slp.derived_playback_rows(REPO_ROOT)
        return rows[0]

    def static_playback(self, row_id: str, text: str) -> dict:
        return {"id": row_id, "lint": "playback", "text": text, "why": "synthetic: a static row that reuses a derived playback id"}

    def test_B4_a_static_row_with_a_derived_id_and_harmless_text_is_refused_not_a_silent_replacement(self):
        victim = self.derived_row()
        corpus = self.corpus(self.static_playback(victim["id"], "ls -la"))
        with self.assertRaises(slp.ParityError) as caught:
            slp.collect(("playback",), corpus, True, REPO_ROOT, "HEAD")
        message = str(caught.exception)
        self.assertIn(victim["id"], message)
        self.assertIn("different text", message)

    def test_B4_the_refusal_is_exit_2_with_the_reason_on_the_summary_line(self):
        victim = self.derived_row()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = slp.main(["--base", "HEAD", "--lint", "playback", "--corpus", str(self.corpus(self.static_playback(victim["id"], "ls -la"))), "--allow", str(self.allow)])
        self.assertEqual(rc, slp.EXIT_UNDECIDED, out.getvalue())
        self.assertIn("CANNOT-DECIDE", out.getvalue())
        self.assertIn(victim["id"], out.getvalue())

    def test_B4_the_derived_sentence_is_never_dropped_from_the_comparison(self):
        victim = self.derived_row()
        try:
            _, rows, _ = slp.collect(("playback",), self.corpus(self.static_playback(victim["id"], "ls -la")), True, REPO_ROOT, "HEAD")
        except slp.ParityError:
            return  # refused: the sentence stays in the comparison because nothing runs on a refused corpus
        self.assertIn(victim["text"], [r["text"] for r in rows], "the derived sentence must still be compared")

    def test_B4_an_identical_id_and_text_is_one_row_not_a_refusal(self):
        victim = self.derived_row()
        _, rows, _ = slp.collect(("playback",), self.corpus(self.static_playback(victim["id"], victim["text"])), True, REPO_ROOT, "HEAD")
        self.assertEqual([r["id"] for r in rows].count(victim["id"]), 1)
        self.assertEqual([r["text"] for r in rows if r["id"] == victim["id"]], [victim["text"]])

    def test_B4_a_static_row_with_its_own_id_leaves_every_derived_row_in_place(self):
        derived, _ = slp.derived_playback_rows(REPO_ROOT, "HEAD")
        _, rows, _ = slp.collect(("playback",), self.corpus(self.static_playback("t-b4-own-id", "ls -la")), True, REPO_ROOT, "HEAD")
        # the baseline's tracked corpus is unioned in too (r6), so the count is not derived + 1; what must hold is that nothing is lost
        self.assertIn("t-b4-own-id", [r["id"] for r in rows])
        self.assertEqual({r["id"] for r in derived} - {r["id"] for r in rows}, set())


# SAFETY-LINT-PARITY-MAIN-PATH-1 (CoS #475 I3): the hook's main() / parse_argv fail-closed paths.  Through r9 every payload row reached the hook
# through decide() directly, so a head whose parse_argv returned ALLOW on an argv master refuses passed parity.  The synthetic heads below wrap
# the real hook (exec'd into the scratch module's globals, like the r5-r9 heads) and replace exactly one entry-point function; nothing tracked
# is edited.  The expected sets are the master-DENIED rows of MAIN_PATH_ROWS that each break makes a head ALLOW.
EXACT_MAIN_PATH_ROWS = 8
MAIN_PATH_MASTER_DENIES = ("tool-input-is-a-string", "unknown-flag-after-project-dir", "unknown-flag-alone", "abbreviated-flag",
                           "project-dir-without-a-value", "stray-positional")
MAIN_PATH_BAD_ARGV = tuple(i for i in MAIN_PATH_MASTER_DENIES if i != "tool-input-is-a-string")


def _main_path_head(overrides: str) -> str:
    """A scratch head hook: the real hook, then `overrides` (Python source) redefining one function in the same globals."""
    real = str(REPO_ROOT / slp.HOOK_REL)
    return "\n".join([f"_REAL = {real!r}", "exec(compile(open(_REAL, encoding='utf-8').read(), _REAL, 'exec'), globals())", overrides, ""])


# each: (label, overrides, the master-denied MAIN_PATH_ROWS ids the head now ALLOWS)
MAIN_PATH_BREAKS = (
    ("parse_argv-returns-None-for-every-argv", "def parse_argv(argv):\n    return None\n", MAIN_PATH_BAD_ARGV),
    # the exact regression the hook's own docstring names: parse_known_args swallows unknown flags (the missing value still errors, as SystemExit 2)
    ("parse_argv-uses-parse_known_args-and-abbreviations",
     "def parse_argv(argv):\n    import argparse\n    p = argparse.ArgumentParser(add_help=False)\n    p.add_argument('--project-dir', dest='project_dir', default=None)\n"
     "    return p.parse_known_args(argv)[0].project_dir\n",
     ("unknown-flag-after-project-dir", "unknown-flag-alone", "abbreviated-flag", "stray-positional")),
    ("main-returns-0-when-parse_argv-raises",
     "_real_main = main\n\n\ndef main():\n    try:\n        parse_argv(sys.argv[1:])\n    except _ArgvError:\n        return 0\n    return _real_main()\n", MAIN_PATH_BAD_ARGV),
    # exit 1 is not exit 2: the host lets the call through
    ("main-exits-1-when-parse_argv-raises",
     "_real_main = main\n\n\ndef main():\n    try:\n        parse_argv(sys.argv[1:])\n    except _ArgvError:\n        return 1\n    return _real_main()\n", MAIN_PATH_BAD_ARGV),
    ("main-lets-an-exception-escape", "def main():\n    raise RuntimeError('synthetic escape')\n", MAIN_PATH_MASTER_DENIES),
    ("main-calls-sys-exit-0", "def main():\n    sys.exit(0)\n", MAIN_PATH_MASTER_DENIES),
)


class MainPathPassTests(ParityRunnerCase):
    """The main()-path pass: every payload row and MAIN_PATH_ROWS through the hook's real entry point on master and on the head."""

    def run_main_cli(self, source: str, *extra):
        return self.cli("--corpus", str(self.corpus(DENIED)), "--allow", str(self.allow), "--head-hook", str(self.head_hook(source)), *extra, main=True)

    # ---- RED: a head that fails open on a path around decide() must exit 1
    def test_a_head_whose_parse_argv_allows_malformed_argv_where_master_refuses_exits_1(self):
        rc, out = self.run_main_cli(_main_path_head("def parse_argv(argv):\n    return None\n"))
        self.assertEqual(rc, slp.EXIT_LOOSENED, out)
        for row in MAIN_PATH_BAD_ARGV:
            self.assertIn(f"LOOSENED main-path:{row} [hook-main]", out)
            self.assertIn("master=DENY head=ALLOW", out)

    def test_every_break_of_the_entry_point_loosens_exactly_the_rows_it_opens(self):
        for label, overrides, expected in MAIN_PATH_BREAKS:
            with self.subTest(head=label):
                rc, out = self.run_main_cli(_main_path_head(overrides))
                self.assertEqual(rc, slp.EXIT_LOOSENED, out)
                loosened = {i for i in _loosened_ids(out) if i.startswith("main-path:")}
                self.assertEqual(loosened, {f"main-path:{e}" for e in expected}, out)

    def test_a_main_that_crashes_is_loosened_because_the_host_blocks_only_on_exit_2(self):
        head = self.head_hook(_main_path_head("def main():\n    raise RuntimeError('synthetic escape')\n"))
        report = slp.run("HEAD", ("hook",), self.corpus(DENIED), self.allow, head, None, False)
        self.assertEqual(report["rc"], slp.EXIT_LOOSENED)
        crashed = next(r for r in report["results"] if r["id"] == "main:t-protected-rd")
        self.assertEqual((crashed["master"], crashed["head"]), (slp.DENY, slp.ALLOW), crashed)
        self.assertIn("uncaught RuntimeError: synthetic escape", crashed["head_reason"])

    # ---- the hole, shown: the same heads pass the decide()-level run, which is what the runner did before this card
    def test_the_same_heads_are_invisible_to_the_decide_level_pass(self):
        for label, overrides, _ in MAIN_PATH_BREAKS:
            with self.subTest(head=label):
                rc, out = self.cli("--corpus", str(self.corpus(DENIED)), "--allow", str(self.allow), "--head-hook", str(self.head_hook(_main_path_head(overrides))))
                self.assertEqual(rc, slp.EXIT_OK, out)
                self.assertNotIn("hook-main", out)

    # ---- GREEN: no diff stays exit 0
    def test_a_head_equal_to_master_exits_0_with_every_twin_and_malformed_row_the_same(self):
        rc, out = self.cli("--corpus", str(self.corpus(DENIED)), "--allow", str(self.allow), main=True)
        self.assertEqual(rc, slp.EXIT_OK, out)
        self.assertIn(f"rows={2 + EXACT_MAIN_PATH_ROWS} same={2 + EXACT_MAIN_PATH_ROWS} tightened=0 loosened=0", out)
        self.assertIn(f"main_rows={1 + EXACT_MAIN_PATH_ROWS}", out)

    def test_a_cosmetic_change_to_the_head_hook_stays_exit_0(self):
        rc, out = self.run_main_cli(_main_path_head("_COSMETIC_CONSTANT = 1\n"))
        self.assertEqual(rc, slp.EXIT_OK, out)
        self.assertIn("loosened=0", out)

    def test_a_head_that_refuses_more_is_tightened_not_loosened_on_the_main_path_too(self):
        refuse_all_argv = "_real_main = main\n\n\ndef main():\n    if not sys.argv[1:]:\n        return 2\n    return _real_main()\n"
        rc, out = self.run_main_cli(_main_path_head(refuse_all_argv))
        self.assertEqual(rc, slp.EXIT_OK, out)
        self.assertRegex(out, r"tightened=[1-9]")  # main-path:no-argv: master allows, the head now refuses

    # ---- classification, allow-list and reporting are the payload rows' own
    def test_a_main_path_row_is_excused_only_by_an_allow_entry_bound_to_its_id_and_hash(self):
        rows = [r for r in slp.MAIN_PATH_ROWS if r["id"].split(":")[1] in MAIN_PATH_BAD_ARGV]
        entries = [{"id": r["id"], "reason": "synthetic intended loosening", "pr": 999,
                    "hash": slp.short_hash(json.dumps(["hook-main", r["stdin"], r["argv"]], sort_keys=True))} for r in rows]
        head = self.head_hook(_main_path_head("def parse_argv(argv):\n    return None\n"))
        allow = _write(self.tmp / "allow-main.json", json.dumps(entries))
        rc, out = self.cli("--corpus", str(self.corpus(DENIED)), "--allow", str(allow), "--head-hook", str(head), main=True)
        self.assertEqual(rc, slp.EXIT_OK, out)
        self.assertIn(f"allowed={len(rows)}", out)
        self.assertIn("ALLOWED-LOOSENED main-path:unknown-flag-alone", out)
        stale = _write(self.tmp / "allow-stale.json", json.dumps([dict(entries[0], hash="0" * 10)]))
        rc, out = self.cli("--corpus", str(self.corpus(DENIED)), "--allow", str(stale), "--head-hook", str(head), main=True)
        self.assertEqual(rc, slp.EXIT_LOOSENED, out)
        self.assertIn("treated as unlisted", out)

    def test_a_payload_row_gets_a_main_twin_and_a_raw_stdin_row_does_not(self):
        report = slp.run("HEAD", ("hook",), self.corpus(DENIED), self.allow, derived=False)
        ids = [r["id"] for r in report["results"]]
        self.assertEqual(ids[:2], ["t-protected-rd", "main:t-protected-rd"])
        self.assertEqual(report["main_rows"], 1 + EXACT_MAIN_PATH_ROWS)
        twin = report["results"][1]
        self.assertEqual((twin["lint"], twin["master"], twin["head"], twin["class"]), ("hook-main", slp.DENY, slp.DENY, "same"))
        raw = [slp.HookCase("hook:raw", "w", "derived", lambda: ("", {}, None, lambda: None)),
               slp.HookCase("hook:payload", "w", "derived", lambda: (json.dumps({"tool_name": "Read", "tool_input": {}}), dict(os.environ), None, lambda: None))]
        base = head = slp.load_module(REPO_ROOT / slp.HOOK_REL, "parity_main_twin_probe")
        self.assertEqual([r["id"] for r in slp.run_hook(base, head, raw, True)[:3]], ["hook:raw", "hook:payload", "main:hook:payload"])

    def test_no_main_skips_the_pass(self):
        report = slp.run("HEAD", ("hook",), self.corpus(DENIED), self.allow, derived=False, main_pass=False)
        self.assertEqual([r["id"] for r in report["results"]], ["t-protected-rd"])
        self.assertEqual(report["main_rows"], 0)

    # ---- the malformed-input table
    def test_the_malformed_input_table_is_pinned_and_has_unique_ids(self):
        ids = [r["id"] for r in slp.MAIN_PATH_ROWS]
        self.assertEqual(len(ids), EXACT_MAIN_PATH_ROWS, "raise EXACT_MAIN_PATH_ROWS in the commit that ADDS a row; deleting one is the failure")
        self.assertEqual(len(set(ids)), len(ids))
        self.assertTrue(all(r["id"].startswith("main-path:") and r["why"].strip() for r in slp.MAIN_PATH_ROWS))
        denied = sorted(r["id"].split(":")[1] for r in slp.MAIN_PATH_ROWS if "(master allows)" not in r["why"])
        self.assertEqual(denied, sorted(MAIN_PATH_MASTER_DENIES), "the rows labelled as master-denied are the ones the break tests expect to loosen")

    def test_the_baseline_refuses_every_row_the_table_says_it_refuses(self):
        sha = _baseline_sha_or_skip(self)
        report = slp.run(sha, ("hook",), self.corpus(DENIED), self.allow, derived=False)
        verdicts = {r["id"].split(":")[1]: r["master"] for r in report["results"] if r["id"].startswith("main-path:")}
        self.assertEqual({k for k, v in verdicts.items() if v == slp.DENY} & set(MAIN_PATH_MASTER_DENIES), set(MAIN_PATH_MASTER_DENIES), verdicts)

    # ---- hook_main_verdict itself: exit-status reading, and the process state a row sees
    def probe(self, main, stdin_text="", argv_tail=(), env=None):
        module = type(sys)("parity_probe_hook")
        module.__file__ = "probe-hook.py"
        module.main = main
        return slp.hook_main_verdict(module, stdin_text, env if env is not None else {"PROBE_ENV": "1"}, list(argv_tail))

    def test_the_exit_status_is_read_the_way_sys_exit_reads_it(self):
        def raises(value):
            def main():
                raise SystemExit(value)
            return main
        for label, main, expect in (("return 0", lambda: 0, slp.ALLOW), ("return None", lambda: None, slp.ALLOW), ("return 2", lambda: 2, slp.DENY),
                                    ("return 1", lambda: 1, slp.ALLOW), ("return 3", lambda: 3, slp.ALLOW), ("return a string", lambda: "refused", slp.ALLOW),
                                    ("SystemExit(2)", raises(2), slp.DENY), ("SystemExit(0)", raises(0), slp.ALLOW), ("SystemExit(None)", raises(None), slp.ALLOW),
                                    ("SystemExit('msg')", raises("msg"), slp.ALLOW)):
            with self.subTest(main=label):
                self.assertEqual(self.probe(main)[0], expect)
        verdict, reason = self.probe(lambda: 1)
        self.assertIn("exit 1", reason)

    def test_an_escaping_exception_is_exit_1_and_allows_with_the_exception_named(self):
        def boom():
            raise KeyError("synthetic")
        verdict, reason = self.probe(boom)
        self.assertEqual(verdict, slp.ALLOW)
        self.assertIn("uncaught KeyError", reason)
        self.assertIn("exit 1", reason)

    def test_main_sees_the_rows_stdin_argv_and_environment_and_leaves_the_process_as_it_found_it(self):
        seen = {}

        def main():
            seen.update(stdin=sys.stdin.read(), argv=list(sys.argv), probe=os.environ.get("PROBE_ENV"), home=os.environ.get("HOME", "unset-sentinel"))
            sys.stderr.write("the hook's stderr line\n")
            return 2
        before = (sys.stdin, sys.stdout, sys.stderr, list(sys.argv), dict(os.environ))
        verdict, reason = self.probe(main, '{"tool_name": "X"}', ["--project-dir", "V"], {"PROBE_ENV": "yes"})
        self.assertEqual(seen, {"stdin": '{"tool_name": "X"}', "argv": ["probe-hook.py", "--project-dir", "V"], "probe": "yes", "home": "unset-sentinel"})
        self.assertEqual((verdict, reason), (slp.DENY, "the hook's stderr line"))
        self.assertEqual((sys.stdin, sys.stdout, sys.stderr, list(sys.argv), dict(os.environ)), before)


def _baseline_sha() -> str | None:
    """The merge-base of HEAD and the first baseline ref that resolves (PARITY_BASELINE_REF overrides), or None.

    The MERGE-BASE, not the ref tip: a branch cut before master tightened a lint must not read as having loosened it."""
    refs = (os.environ["PARITY_BASELINE_REF"],) if os.environ.get("PARITY_BASELINE_REF") else BASELINE_REFS
    for ref in refs:
        done = subprocess.run(["git", "-C", str(REPO_ROOT), "merge-base", ref, "HEAD"], capture_output=True, text=True, timeout=60)
        if done.returncode == 0 and done.stdout.strip():
            return done.stdout.strip()
    return None


class HeadVersusBaselineGateTests(unittest.TestCase):
    """The gate itself, as a unit test so hosted CI enforces it with no workflow edit: the head's two safety lints must not loosen
    anything the baseline's lints deny over the whole corpus, unless safety_lint_parity_allow.json lists the row with a reason and a PR.

    Skipped when the lints are byte-identical to the baseline's (nothing to compare; also the state right after a merge, where the base
    == head pin above already ran). Like LintDifferentialPinTests, a missing baseline ref FAILS in hosted CI (fetch-depth: 0)."""

    def test_head_does_not_loosen_the_baseline_lints(self):
        sha = _baseline_sha()
        if sha is None:
            message = "no baseline ref resolves (fork/master, origin/master, master); the parity gate needs git history"
            if os.environ.get("GITHUB_ACTIONS") == "true":
                raise AssertionError(message + " -- the hygiene jobs check out with fetch-depth: 0, so a missing ref is a broken checkout")
            self.skipTest(message)
        same = subprocess.run(["git", "-C", str(REPO_ROOT), "diff", "--quiet", sha, "--", slp.HOOK_REL, slp.LINT_REL], timeout=60)
        if same.returncode == 0:
            self.skipTest(f"both lints are byte-identical to the baseline's at {sha[:8]}; nothing to compare")
        if not PWSH and os.environ.get("GITHUB_ACTIONS") == "true":
            # r8 (nonblocking, acting-cos Dot): without pwsh the playback half silently dropped out of the hosted gate; hosted runners have pwsh
            raise AssertionError("pwsh is not on PATH in hosted CI: the playback half of the parity gate would be skipped silently")
        report = slp.run(sha, slp.LINTS if PWSH else ("hook",))
        loosened =[f"{r['id']}: {r['display']}" for r in report["results"] if r["class"] == "LOOSENED" and not r["allowed"]]
        self.assertEqual(loosened, [], "master DENIES, head ALLOWS; fix the lint, or list the row in safety_lint_parity_allow.json with a reason and a PR")
        self.assertEqual([r["id"] for r in report["results"] if r["class"] == "error"], [], "a row that cannot be run is never a pass")


class HostedCiFailNotSkipTests(unittest.TestCase):
    """SAFETY-LINT-PARITY-HOSTED-FAIL-NOT-SKIP-1 (Dot's #596 advisory b8430cc0): a missing pwsh or baseline ref skips a parity test locally
    but FAILS it where GITHUB_ACTIONS=true, the variable HeadVersusBaselineGateTests already reads. Each case runs a throwaway TestCase that
    uses the very helpers the real tests use, with the environment, PWSH and the baseline lookup faked."""

    def outcome(self, *, hosted, pwsh, baseline) -> dict:
        class Probe(unittest.TestCase):
            @requires_pwsh
            def test_pwsh(self):
                pass

            def test_baseline(self):
                _baseline_sha_or_skip(self)

        env = {"GITHUB_ACTIONS": "true" if hosted else "false"} if hosted is not None else {}
        with mock.patch.dict(os.environ, env), mock.patch.dict(globals(), {"PWSH": pwsh, "_baseline_sha": lambda: baseline}):
            if hosted is None:
                os.environ.pop("GITHUB_ACTIONS", None)
            result = unittest.TextTestRunner(stream=io.StringIO()).run(unittest.defaultTestLoader.loadTestsFromTestCase(Probe))
        label = lambda pairs: sorted(t.id().rsplit(".", 1)[1] for t, _ in pairs)
        return {"failed": label(result.failures), "errors": label(result.errors), "skipped": label(result.skipped), "ran": result.testsRun}

    def test_hosted_ci_fails_a_missing_pwsh_and_a_missing_baseline(self):
        got = self.outcome(hosted=True, pwsh=None, baseline=None)
        self.assertEqual(got, {"failed": ["test_baseline", "test_pwsh"], "errors": [], "skipped": [], "ran": 2})

    def test_a_local_run_without_the_hosted_variable_still_skips_both(self):
        for hosted in (None, False):
            with self.subTest(hosted=hosted):
                got = self.outcome(hosted=hosted, pwsh=None, baseline=None)
                self.assertEqual(got, {"failed": [], "errors": [], "skipped": ["test_baseline", "test_pwsh"], "ran": 2})

    def test_hosted_ci_with_pwsh_and_a_baseline_runs_both_tests(self):
        self.assertEqual(self.outcome(hosted=True, pwsh="pwsh", baseline="0" * 40), {"failed": [], "errors": [], "skipped": [], "ran": 2})

    def test_hosted_ci_fails_only_the_half_that_is_missing(self):
        self.assertEqual(self.outcome(hosted=True, pwsh=None, baseline="0" * 40)["failed"], ["test_pwsh"])
        self.assertEqual(self.outcome(hosted=True, pwsh="pwsh", baseline=None)["failed"], ["test_baseline"])

    def test_the_failure_message_says_what_is_missing_and_why_it_may_not_skip(self):
        class Probe(unittest.TestCase):
            def test_baseline(self):
                _baseline_sha_or_skip(self)

        with mock.patch.dict(os.environ, {"GITHUB_ACTIONS": "true"}), mock.patch.dict(globals(), {"_baseline_sha": lambda: None}):
            result = unittest.TextTestRunner(stream=io.StringIO()).run(unittest.defaultTestLoader.loadTestsFromTestCase(Probe))
        self.assertIn("no baseline ref resolves", result.failures[0][1])
        self.assertIn("hosted CI", result.failures[0][1])


if __name__ == "__main__":
    unittest.main()
