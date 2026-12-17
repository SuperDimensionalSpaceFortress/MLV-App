"""GPU-PREVIEW-MATRIX-PRODUCER-1 r4: hosted CI red on bc0347f23 (Repo Hygiene Python ubuntu shard 1/7).

1. The challenge publish took a second name on POSIX (a hard link of the staging file, then an unlink of the staging
   name). OWNER-FOOTAGE-NO-HARDLINK-1 forbids a hard link anywhere under tools/, and when the unlink failed the staging
   name stayed behind beside a challenge with two names. The POSIX branch is driven here on any host by reporting a
   non-Windows os.name to the producer, so the Linux-only failure reproduces on the Windows lane host too.
2. The producer source carries no hard-link primitive, read with the guard's own scanner.
"""
from __future__ import annotations

import contextlib
import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools.repo_hygiene import gpu_preview_matrix as gpm
from tools.repo_hygiene import test_gpu_preview_matrix as base
from tools.repo_hygiene import test_owner_footage_no_hardlink_class as guard

PRODUCER = Path(gpm.__file__).resolve()


def _cli():
    return base.CommandLineTests("test_end_to_end")


def _issuing(ev: Path) -> list[str]:
    return sorted(p.name for p in ev.iterdir() if p.name.endswith(".issuing"))


class PosixPublishTests(unittest.TestCase):
    """Each case runs once with the platform the host has and once with the POSIX branch forced."""

    PLATFORMS = ("host", "posix")

    def _platform(self, which):
        return mock.patch.object(gpm.os, "name", "posix") if which == "posix" else contextlib.nullcontext()

    def test_a_failing_unlink_never_leaves_a_staging_name_or_a_second_name(self):
        for which in self.PLATFORMS:
            with self.subTest(platform=which), tempfile.TemporaryDirectory() as t:
                req, ev = _cli().setup_request(Path(t), world=[])
                path = ev / ("main-s1.jsonl" + gpm.CHALLENGE_SUFFIX)
                with self._platform(which), \
                        mock.patch.object(gpm.os, "unlink", side_effect=PermissionError(32, "sharing violation")):
                    nonce = gpm.issue_challenge(req, ev, "main-s1.jsonl")
                self.assertEqual(_issuing(ev), [])
                self.assertEqual(os.stat(path).st_nlink, 1)
                self.assertEqual(gpm.load_nonce(ev, "main-s1.jsonl", *gpm.load_binding(req)[2:],
                                                gpm.request_instance(req)), nonce)

    def test_a_second_issue_is_refused_and_keeps_the_first_challenge(self):
        for which in self.PLATFORMS:
            with self.subTest(platform=which), tempfile.TemporaryDirectory() as t:
                req, ev = _cli().setup_request(Path(t), world=[])
                path = ev / ("main-s1.jsonl" + gpm.CHALLENGE_SUFFIX)
                with self._platform(which):
                    gpm.issue_challenge(req, ev, "main-s1.jsonl")
                    first = path.read_bytes()
                    with self.assertRaises(gpm.Refusal):
                        gpm.issue_challenge(req, ev, "main-s1.jsonl")
                self.assertEqual(path.read_bytes(), first)
                self.assertEqual(_issuing(ev), [])

    def test_a_challenge_that_appears_while_staging_is_never_replaced(self):
        # the exclusivity race: another issuer publishes between the pre-check and this issuer's publish
        for which in self.PLATFORMS:
            with self.subTest(platform=which), tempfile.TemporaryDirectory() as t:
                req, ev = _cli().setup_request(Path(t), world=[])
                path = ev / ("main-s1.jsonl" + gpm.CHALLENGE_SUFFIX)
                real_fsync = os.fsync

                def racing_fsync(fd):
                    real_fsync(fd)
                    if not path.exists():
                        path.write_bytes(b"the other issuer\n")

                with self._platform(which), mock.patch.object(gpm.os, "fsync", side_effect=racing_fsync):
                    with self.assertRaises(gpm.Refusal):
                        gpm.issue_challenge(req, ev, "main-s1.jsonl")
                self.assertEqual(path.read_bytes(), b"the other issuer\n")
                self.assertEqual(_issuing(ev), [])

    def test_a_failed_publish_withdraws_its_claim_and_a_retry_issues(self):
        for which in self.PLATFORMS:
            with self.subTest(platform=which), tempfile.TemporaryDirectory() as t:
                req, ev = _cli().setup_request(Path(t), world=[])
                path = ev / ("main-s1.jsonl" + gpm.CHALLENGE_SUFFIX)
                with self._platform(which), \
                        mock.patch.object(gpm.os, "replace", side_effect=PermissionError(5, "denied")), \
                        mock.patch.object(gpm.os, "rename", side_effect=PermissionError(5, "denied")):
                    with self.assertRaises(OSError):
                        gpm.issue_challenge(req, ev, "main-s1.jsonl")
                self.assertFalse(os.path.lexists(path))
                self.assertEqual(_issuing(ev), [])
                with self._platform(which):
                    gpm.issue_challenge(req, ev, "main-s1.jsonl")
                self.assertTrue(path.is_file())


class NoSecondNameTests(unittest.TestCase):
    def test_the_producer_carries_no_hard_link_primitive(self):
        self.assertEqual(guard.hard_link_hits(PRODUCER), [])


if __name__ == "__main__":
    unittest.main()
