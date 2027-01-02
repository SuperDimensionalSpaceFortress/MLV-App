"""GPU-PREVIEW-MATRIX-PRODUCER-1 r2, pass 5: findings of review-adversary-GPU-PREVIEW-MATRIX-PRODUCER-1-r2-a8183efc.

A1 feeds its input (a staging cleanup that fails after a successful issue) and fails on a8183efcd. A2 is the LR-01
lying-field regression: one independent lie per request-binding field read by a gate this card added or changed.
"""
from __future__ import annotations

import hashlib
import json
import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools.repo_hygiene import gpu_preview_matrix as gpm
from tools.repo_hygiene import test_gpu_preview_matrix as base
from tools.repo_hygiene.test_gpu_preview_matrix import BINDING, assemble, find, good_world


def _cli():
    return base.CommandLineTests("test_end_to_end")


class StagingTests(unittest.TestCase):
    def test_p5_A1_a_stuck_staging_cleanup_never_leaves_a_second_name_or_an_unknown_entry(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp, world=[])
            path = ev / ("main-s1.jsonl" + gpm.CHALLENGE_SUFFIX)
            with mock.patch.object(gpm.os, "unlink", side_effect=PermissionError(32, "sharing violation")):
                try:
                    nonce = gpm.issue_challenge(req, ev, "main-s1.jsonl")
                except gpm.Refusal:
                    nonce = None
            leftovers = [p.name for p in ev.iterdir() if p.name.endswith(".issuing")]
            if nonce is not None:
                self.assertEqual(leftovers, [])
                self.assertEqual(os.stat(path).st_nlink, 1)
            # r6 A9: a retry never removes a staging file it did not make (it may be a running issue's): it refuses by
            # name until the operator removes what the failed cleanup left, then it issues
            if not path.exists():
                if leftovers:
                    with self.assertRaises(gpm.Refusal) as caught:
                        gpm.issue_challenge(req, ev, "main-s1.jsonl")
                    self.assertEqual(caught.exception.code, "STAGING_LEFTOVER")
                    for name in leftovers:
                        (ev / name).unlink()
                gpm.issue_challenge(req, ev, "main-s1.jsonl")
            self.assertEqual([p.name for p in ev.iterdir() if p.name.endswith(".issuing")], [])

    def test_p5_A1_a_failed_write_then_a_retry_leaves_no_staging(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp, world=[])
            with mock.patch.object(gpm.os, "fsync", side_effect=OSError(112, "disk full")), \
                    mock.patch.object(gpm.os, "unlink", side_effect=PermissionError(32, "sharing violation")):
                with self.assertRaises(OSError):
                    gpm.issue_challenge(req, ev, "main-s1.jsonl")
            for p in [p for p in ev.iterdir() if p.name.endswith(".issuing")]:
                with self.assertRaises(gpm.Refusal) as caught:
                    gpm.issue_challenge(req, ev, "main-s1.jsonl")
                self.assertEqual(caught.exception.code, "STAGING_LEFTOVER")      # r6 A9: never removed by a peer
                p.unlink()
            gpm.issue_challenge(req, ev, "main-s1.jsonl")
            self.assertEqual([p.name for p in ev.iterdir() if p.name.endswith(".issuing")], [])


class LyingFieldTests(unittest.TestCase):
    """LR-01: each field a gate reads is lied about alone, and the gate refuses."""

    def test_consent_record_fields(self):
        registry = gpm.committed_consent()
        rec = next(r for r in registry["records"] if r["venue"] == "bachelor" and r["clipId"] == "M16-1243")
        gpm.require_consent(dict(registry, records=[rec]), "bachelor", "M16-1243")      # the honest record passes
        for field, lie in (("recordedBy", "agent"), ("venue", "ultra-magnus"), ("clipId", "M16-1456"),
                           ("ownerLineSha256", "0" * 64), ("ownerLine", "CLIP bachelor: M16-1456"),
                           ("recordedUtc", "2026-12-14")):
            with self.subTest(field=field):
                with self.assertRaises(gpm.Refusal):
                    gpm.require_consent(dict(registry, records=[dict(rec, **{field: lie})]), "bachelor", "M16-1243")

    def test_request_and_binding_fields(self):
        plan = {"source": BINDING["source"], "host": "bachelor", "attempt": 1, "cases": ["preview"]}
        lies = [("request", "host", "ultra-magnus"), ("binding", "host", "ultra-magnus"),
                ("request", "source", "1" * 40), ("binding", "source", "1" * 40),
                ("binding", "exe", "x"), ("binding", "dll", "x"), ("binding", "archive", "x"),
                ("binding", "release_manifest", "x"), ("binding", "cuda_manifest", "x"),
                ("request", "attempt", 0), ("request", "cases", ["export"])]
        with tempfile.TemporaryDirectory() as t:
            req = Path(t)
            (req / "request.json").write_text(json.dumps(plan))
            (req / "binding.json").write_text(json.dumps(BINDING))
            gpm.load_binding(req)                                                         # honest files pass
            for which, field, lie in lies:
                with self.subTest(which=which, field=field):
                    good = plan if which == "request" else BINDING
                    (req / f"{which}.json").write_text(json.dumps(dict(good, **{field: lie})))
                    with self.assertRaises(gpm.Refusal):
                        gpm.load_binding(req)
                    (req / f"{which}.json").write_text(json.dumps(good))

    def test_session_head_fields_against_the_binding(self):
        for field, lie in (("source", "1" * 40), ("exe_sha256", "c" * 64), ("dll_sha256", "c" * 64),
                           ("host", "ultra-magnus")):
            with self.subTest(field=field):
                world = good_world()
                find(world, "main-s1.jsonl").head[field] = lie
                rows, refusals = assemble(world)
                self.assertTrue(any(r.get("session") == "main-s1.jsonl" for r in refusals))
                self.assertNotIn((1, "cold"), {(r["scale"], r["mode"]) for r in rows})

    def test_challenge_fields(self):
        with tempfile.TemporaryDirectory() as t:
            ev = Path(t) / "ev"
            ev.mkdir()
            req = Path(t)
            honest = {"schema": gpm.CHALLENGE_SCHEMA, "session": "main-s1.jsonl", "nonce": "a" * 32,
                      "request_sha256": "1" * 64, "binding_sha256": "2" * 64,
                      "request_dir_sha256": gpm.request_instance(req)}
            path = ev / ("main-s1.jsonl" + gpm.CHALLENGE_SUFFIX)

            def load(doc):
                path.write_text(json.dumps(doc))
                return gpm.load_nonce(ev, "main-s1.jsonl", "1" * 64, "2" * 64, gpm.request_instance(req))

            self.assertEqual(load(honest), "a" * 32)
            for field, lie in (("schema", "other"), ("session", "main-s2.jsonl"), ("nonce", "zz"),
                               ("request_sha256", "3" * 64), ("binding_sha256", "3" * 64),
                               ("request_dir_sha256", hashlib.sha256(b"elsewhere").hexdigest())):
                with self.subTest(field=field):
                    with self.assertRaises(gpm.Refusal):
                        load(dict(honest, **{field: lie}))


if __name__ == "__main__":
    unittest.main()
