"""GPU-PREVIEW-MATRIX-PRODUCER-1 r5: the four blockers of review-pr1115-sol-r4 on 90f073016.

1. A POSIX publish whose close of the exclusive claim fails left an empty final challenge, and a withdrawal that could
   not unlink was swallowed (also after publication, on the LATE_CHALLENGE path).
2. An unreadable metadata lookup (EIO, EACCES) of result.json or the session evidence read as "absent", so a late
   challenge was published as fresh.
3. The cross-session digest census remembered only the first session of a digest, so the verdict depended on order.
4. A UTC offset with minutes above 59 (or hours above 23) passed the consent timestamp gate.

The POSIX branch is driven on any host by reporting a non-Windows os.name, as r4 does.
"""
from __future__ import annotations

import contextlib
import datetime
import errno
import os
import random
import tempfile
import unittest
from itertools import permutations
from pathlib import Path
from unittest import mock

from tools.repo_hygiene import gpu_preview_matrix as gpm
from tools.repo_hygiene import test_gpu_preview_matrix as base
from tools.repo_hygiene.test_gpu_preview_matrix import A, assemble, find, good_world

PLATFORMS = ("host", "posix")
SESSION = "main-s1.jsonl"


def _cli():
    return base.CommandLineTests("test_end_to_end")


def _platform(which):
    return mock.patch.object(gpm.os, "name", "posix") if which == "posix" else contextlib.nullcontext()


def _issuing(ev: Path) -> list[str]:
    return sorted(p.name for p in ev.iterdir() if p.name.endswith(".issuing"))


def _posix_lexists(path) -> bool:
    """The POSIX os.path.lexists: any lstat error reads as absent (what the producer used to call)."""
    try:
        os.lstat(path)
    except (OSError, ValueError):
        return False
    return True


class _Probe:
    """Makes the lstat of one path fail with an errno once armed (every other path is read for real)."""

    def __init__(self, target: Path, code: int):
        self.target, self.code, self.armed, self.real = os.fspath(target), code, False, os.lstat

    def __call__(self, path, *args, **kwargs):
        if self.armed and os.fspath(path) == self.target:
            raise OSError(self.code, os.strerror(self.code))
        return self.real(path, *args, **kwargs)


class PublishWithdrawalTests(unittest.TestCase):
    def test_r5_F1_a_failed_close_of_the_claim_withdraws_it_and_a_retry_issues(self):
        for which in PLATFORMS[1:]:
            with self.subTest(platform=which), tempfile.TemporaryDirectory() as t:
                req, ev = _cli().setup_request(Path(t), world=[])
                path = ev / (SESSION + gpm.CHALLENGE_SUFFIX)
                real_close, calls = os.close, []

                def failing_close(fd):
                    real_close(fd)
                    calls.append(fd)
                    if len(calls) == 1:
                        raise OSError(errno.EIO, "input/output error")

                with _platform(which), mock.patch.object(gpm.os, "close", failing_close):
                    with self.assertRaises(OSError):
                        gpm.issue_challenge(req, ev, SESSION)
                self.assertEqual(len(calls), 1)
                self.assertFalse(os.path.lexists(path), "an empty final challenge was left behind")
                self.assertEqual(_issuing(ev), [])
                with _platform(which):
                    gpm.issue_challenge(req, ev, SESSION)
                self.assertGreater(path.stat().st_size, 0)

    def test_r5_F1_a_claim_that_cannot_be_withdrawn_is_refused_by_name_not_swallowed(self):
        for which in PLATFORMS[1:]:
            with self.subTest(platform=which), tempfile.TemporaryDirectory() as t:
                req, ev = _cli().setup_request(Path(t), world=[])
                path = ev / (SESSION + gpm.CHALLENGE_SUFFIX)
                with _platform(which), \
                        mock.patch.object(gpm.os, "replace", side_effect=OSError(errno.EROFS, "read-only")), \
                        mock.patch.object(gpm.os, "unlink", side_effect=OSError(errno.EROFS, "read-only")):
                    with self.assertRaises(gpm.Refusal) as caught:
                        gpm.issue_challenge(req, ev, SESSION)
                self.assertEqual(caught.exception.code, "CLAIM_NOT_WITHDRAWN")
                self.assertNotIn(os.fspath(path), str(caught.exception))
                self.assertTrue(os.path.lexists(path))     # the refusal says so; nothing pretends it was removed

    def test_r5_F1_a_published_challenge_that_cannot_be_withdrawn_is_refused_by_name(self):
        for which in PLATFORMS:
            with self.subTest(platform=which), tempfile.TemporaryDirectory() as t:
                req, ev = _cli().setup_request(Path(t), world=[])
                path = ev / (SESSION + gpm.CHALLENGE_SUFFIX)
                result = req / "result.json"
                swap = "rename" if which == "host" and os.name == "nt" else "replace"
                real = getattr(os, swap)

                def publish_then_result(src, dst):
                    real(src, dst)
                    result.write_text("{}")             # the result appears in the instant of the publish

                with _platform(which), mock.patch.object(gpm.os, swap, publish_then_result), \
                        mock.patch.object(gpm.os, "unlink", side_effect=OSError(errno.EROFS, "read-only")):
                    with self.assertRaises(gpm.Refusal) as caught:
                        gpm.issue_challenge(req, ev, SESSION)
                self.assertEqual(caught.exception.code, "CLAIM_NOT_WITHDRAWN")
                self.assertTrue(os.path.lexists(path))


class UnreadableFreshnessTests(unittest.TestCase):
    """An lstat that fails for any reason but absence is unknown, never absent."""

    def _issue_with_probe(self, which, target_of, arm_after_publish: bool):
        with tempfile.TemporaryDirectory() as t:
            req, ev = _cli().setup_request(Path(t), world=[])
            path = ev / (SESSION + gpm.CHALLENGE_SUFFIX)
            probe = _Probe(target_of(req, ev), errno.EIO)
            swap = "rename" if which == "host" and os.name == "nt" else "replace"
            real = getattr(os, swap)

            def publish_then_arm(src, dst):
                real(src, dst)
                probe.armed = True

            probe.armed = not arm_after_publish
            with _platform(which), mock.patch.object(gpm.os.path, "lexists", _posix_lexists), \
                    mock.patch.object(gpm.os, "lstat", probe), \
                    mock.patch.object(gpm.os, swap, publish_then_arm if arm_after_publish else real):
                outcome = None
                try:
                    outcome = gpm.issue_challenge(req, ev, SESSION)
                except gpm.Refusal as exc:
                    outcome = exc
            return outcome, os.path.lexists(path), _issuing(ev)

    def test_r5_F2_an_unreadable_result_probe_after_the_publish_withdraws_the_challenge(self):
        for which in PLATFORMS:
            for name, target in (("result", lambda req, ev: req / "result.json"),
                                 ("evidence", lambda req, ev: ev.resolve() / SESSION)):
                with self.subTest(platform=which, probe=name):
                    outcome, left, staging = self._issue_with_probe(which, target, arm_after_publish=True)
                    self.assertIsInstance(outcome, gpm.Refusal, f"a nonce was returned: {outcome!r}")
                    self.assertEqual(outcome.code, "FRESHNESS_UNREADABLE")
                    self.assertFalse(left, "the challenge was kept although its freshness could not be read")
                    self.assertEqual(staging, [])

    def test_r5_F2_an_unreadable_probe_before_anything_is_written_refuses_and_creates_nothing(self):
        for which in PLATFORMS:
            with self.subTest(platform=which):
                outcome, left, staging = self._issue_with_probe(which, lambda req, ev: req / "result.json",
                                                                arm_after_publish=False)
                self.assertIsInstance(outcome, gpm.Refusal)
                self.assertEqual(outcome.code, "FRESHNESS_UNREADABLE")
                self.assertFalse(left)
                self.assertEqual(staging, [])

    def test_r5_F2_an_unreadable_final_name_probe_is_not_an_absent_challenge(self):
        for which in PLATFORMS:
            with self.subTest(platform=which):
                outcome, left, staging = self._issue_with_probe(
                    which, lambda req, ev: ev.resolve() / (SESSION + gpm.CHALLENGE_SUFFIX), arm_after_publish=False)
                self.assertIsInstance(outcome, gpm.Refusal)
                self.assertEqual(outcome.code, "FRESHNESS_UNREADABLE")
                self.assertEqual(staging, [])

    def test_r5_F2_absence_is_still_absence(self):
        for which in PLATFORMS:
            with self.subTest(platform=which), tempfile.TemporaryDirectory() as t:
                req, ev = _cli().setup_request(Path(t), world=[])
                with _platform(which):
                    nonce = gpm.issue_challenge(req, ev, SESSION)
                self.assertRegex(nonce, r"^[0-9a-f]{32}$")
                self.assertFalse(gpm._present(Path(t) / "no-such-entry", "x"))
                self.assertFalse(gpm._present(req / "request.json" / "child", "x"))     # ENOTDIR is absence too
                self.assertTrue(gpm._present(req / "request.json", "x"))


class DigestCensusTests(unittest.TestCase):
    DIGEST = "e" * 64

    def _world(self, frames: dict) -> list:
        """Valid no-readback sessions that each report one shared digest for the given frame of clip A."""
        world = good_world()
        for scale, frame in frames.items():
            n = find(world, f"noreadback-s{scale}.jsonl")
            first = base.presents(n, "no-readback")[0]
            first["digest"]["sha256"] = self.DIGEST
            first["frame"] = frame
        return world

    def _unchanged(self, refusals) -> set:
        return {r["session"] for r in refusals if r.get("code") == "UNCHANGED_IMAGE"}

    def test_r5_F3_a_third_session_that_agrees_with_the_first_is_refused_too(self):
        names = {"noreadback-s1.jsonl", "noreadback-s2.jsonl", "noreadback-s4.jsonl"}
        rows, refusals = assemble(self._world({1: 10, 2: 11, 4: 10}))
        self.assertEqual(self._unchanged(refusals) & names, names)
        self.assertTrue(all(self.DIGEST not in str(r) for r in rows))
        self.assertNotIn((4, "no-readback"), {(r["scale"], r["mode"]) for r in rows})

    def test_r5_F3_the_verdict_does_not_depend_on_session_order(self):
        names = {"noreadback-s1.jsonl", "noreadback-s2.jsonl", "noreadback-s4.jsonl"}
        for order in permutations((1, 2, 4)):
            with self.subTest(order=order):
                world = self._world({1: 10, 2: 11, 4: 10})
                by_scale = {s: find(world, f"noreadback-s{s}.jsonl") for s in order}
                rest = [s for s in world if s not in by_scale.values()]
                _, refusals = assemble([by_scale[s] for s in order] + rest)
                self.assertEqual(self._unchanged(refusals) & names, names)

    def test_r5_F3_sessions_that_agree_on_one_identity_are_not_refused(self):
        _, refusals = assemble(self._world({1: 10, 2: 10, 4: 10}))
        self.assertEqual(self._unchanged(refusals), set())

    def test_r5_F3_the_census_matches_an_exact_oracle_on_generated_streams(self):
        rng = random.Random(0x5EED)
        for case in range(400):
            sessions = []
            for i in range(rng.randint(1, 7)):
                events = [{"kind": "present", "clip": rng.choice("ab"), "frame": rng.randint(0, 2),
                           "digest": {"sha256": rng.choice("0123")}} for _ in range(rng.randint(0, 4))]
                events.insert(rng.randint(0, len(events)), {"kind": "clip_open", "token": "a"})
                sessions.append({"name": f"s{i}", "events": events})
            oracle = set()
            for digest in "0123":
                users = [(s["name"], f"{e['clip']}:{e['frame']}") for s in sessions for e in s["events"]
                         if e["kind"] == "present" and e["digest"]["sha256"] == digest]
                if len({ident for _, ident in users}) > 1:
                    oracle |= {name for name, _ in users}
            with self.subTest(case=case):
                self.assertEqual(gpm._census_conflicts(sessions), oracle)
                shuffled = sessions[:]
                rng.shuffle(shuffled)
                self.assertEqual(gpm._census_conflicts(shuffled), oracle)


class OffsetGrammarTests(unittest.TestCase):
    """RFC 3339 time-numoffset: hours 00-23 and minutes 00-59."""

    def _record(self, stamp):
        registry = gpm.committed_consent()
        rec = next(r for r in registry["records"] if r["venue"] == "bachelor" and r["clipId"] == "M16-1243")
        return dict(registry, records=[dict(rec, recordedUtc=stamp)])

    def test_r5_F4_a_minute_offset_above_59_does_not_admit_the_clip(self):
        for stamp in ("2026-12-14T00:00:00+00:60", "2026-12-14T00:00:00-03:99", "2026-12-14T00:00:00+23:60"):
            with self.subTest(stamp=stamp):
                with self.assertRaises(gpm.Refusal):
                    gpm.require_consent(self._record(stamp), "bachelor", "M16-1243")
        gpm.require_consent(self._record("2026-12-14T00:00:00+05:30"), "bachelor", "M16-1243")

    def test_r5_F4_every_offset_matches_the_grammar_exactly(self):
        for sign in "+-":
            for hh in range(100):
                for mm in range(100):
                    stamp = f"2026-12-14T00:00:00{sign}{hh:02d}:{mm:02d}"
                    self.assertEqual(gpm._timestamp(stamp), hh <= 23 and mm <= 59, stamp)

    def test_r5_F4_generated_timestamps_match_an_exact_oracle(self):
        rng = random.Random(0xC0FFEE)
        for _ in range(3000):
            y, mo, d = rng.randint(1999, 2099), rng.randint(0, 13), rng.randint(0, 32)
            h, mi, s = rng.randint(0, 25), rng.randint(0, 61), rng.randint(0, 61)
            zone = rng.choice(["Z", f"{rng.choice('+-')}{rng.randint(0, 25):02d}:{rng.randint(0, 61):02d}"])
            frac = rng.choice(["", f".{rng.randint(0, 999999):06d}", f".{rng.randint(0, 9)}"])
            stamp = f"{y:04d}-{mo:02d}-{d:02d}T{h:02d}:{mi:02d}:{s:02d}{frac}{zone}"
            try:
                datetime.datetime(y, mo, d, h, mi, s)
                valid = True
            except ValueError:
                valid = False
            if zone != "Z":
                valid = valid and int(zone[1:3]) <= 23 and int(zone[4:6]) <= 59
            self.assertEqual(gpm._timestamp(stamp), valid, stamp)


if __name__ == "__main__":
    unittest.main()
