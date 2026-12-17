"""GPU-PREVIEW-MATRIX-PRODUCER-1 r2: each test feeds the `input` of one finding of adversary pass
review-adversary-GPU-PREVIEW-MATRIX-PRODUCER-1-r1-96667c4f (A1..A13) and fails on 96667c4fb.

Fixtures are the synthetic headers and honest emitter of test_gpu_preview_matrix; no footage is read or written.
Every destructive input (an output aimed at an input) is aimed at a temporary copy, never at the checkout.
"""
from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools.repo_hygiene import gpu_preview_matrix as gpm
from tools.repo_hygiene import test_gpu_preview_matrix as base
from tools.repo_hygiene.test_gpu_preview_matrix import (A, BINDING, CLIP_A_BYTES, FOOTAGE_TABLE, Session, assemble,
                                                        find, good_world)


def _cli():
    """The command-line fixture of the base suite (held by module, so its tests are not collected twice here)."""
    return base.CommandLineTests("test_end_to_end")


def _rows(doc):
    return {(r["scale"], r["mode"]) for r in doc["preview"]}


class OutputIdentityTests(unittest.TestCase):
    def test_r2_A1_an_alias_spelling_of_a_verified_part_is_not_an_output(self):
        cli = _cli()
        aliases = ["a.bin.", "a.bin "] if os.name == "nt" else ["a.bin."]
        for alias in aliases:
            with tempfile.TemporaryDirectory() as t:
                tmp = Path(t)
                req, ev = cli.setup_request(tmp)
                out = Path(str(tmp / "a.bin")[:-len("a.bin")] + alias)
                code, err = cli.run_quiet(cli.argv(tmp, req, ev, out))
                self.assertEqual(code, 1, alias)
                self.assertEqual((tmp / "a.bin").read_bytes(), CLIP_A_BYTES, alias)

    def test_r2_A1_a_hard_link_of_an_input_is_not_an_output(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp)
            try:
                os.link(req / "binding.json", tmp / "same.json")
            except OSError:
                self.skipTest("this host cannot create hard links")
            code, err = cli.run_quiet(cli.argv(tmp, req, ev, tmp / "same.json"))
            self.assertEqual(code, 1)
            self.assertIn("INPUT_OVERWRITE", err)

    def test_r2_A2_the_committed_consent_registry_is_an_implicit_input(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp)
            fake = tmp / "repo"
            registry = fake / gpm.CONSENT_PATH
            registry.parent.mkdir(parents=True)
            registry.write_bytes(b'{"schema": "registry stand-in"}\n')
            with mock.patch.object(gpm, "REPO", fake):
                code, err = cli.run_quiet(cli.argv(tmp, req, ev, registry))
                self.assertEqual(code, 1)
                self.assertEqual(registry.read_bytes(), b'{"schema": "registry stand-in"}\n')
                other = fake / "tools" / "gates" / "verify_consented_footage.py"
                other.parent.mkdir(parents=True)
                other.write_bytes(b"# protected\n")
                self.assertEqual(cli.run_quiet(cli.argv(tmp, req, ev, other))[0], 1)
                self.assertEqual(other.read_bytes(), b"# protected\n")

    def test_r2_A7_a_concurrent_assembly_cannot_publish_over_a_running_one(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp)
            bad = tmp / "bad-request"
            bad.mkdir()
            (bad / "request.json").write_bytes((req / "request.json").read_bytes())
            (bad / "binding.json").write_text("[]")
            out = tmp / "shared" / "matrix.json"
            real_publish = gpm.publish
            seen = {}

            def interleaved(real_out, *args):
                if "b" not in seen:
                    seen["b"] = None                                          # B's own publish goes straight through
                    seen["b"] = cli.run_quiet(cli.argv(tmp, bad, ev, out))   # B starts while A is running
                real_publish(real_out, *args)

            with mock.patch.object(gpm, "publish", interleaved):
                code_a, _ = cli.run_quiet(cli.argv(tmp, req, ev, out))
            self.assertEqual(code_a, 0)
            self.assertEqual(seen["b"][0], 1)
            self.assertIn("OUTPUT_LOCKED", seen["b"][1])
            self.assertEqual(json.loads(out.read_text())["status"], "measured")


class InputReadTests(unittest.TestCase):
    def test_r2_A3_request_children_are_never_read_through_a_link(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp, world=[])
            appr = tmp / "approved"
            appr.mkdir()
            (appr / "binding.json").write_bytes((req / "binding.json").read_bytes())
            (req / "binding.json").unlink()
            try:
                (req / "binding.json").symlink_to(appr / "binding.json")
            except OSError:
                try:
                    os.link(appr / "binding.json", req / "binding.json")
                except OSError:
                    self.skipTest("this host can create neither symbolic nor hard links")
            with self.assertRaises(gpm.Refusal):
                gpm.issue_challenge(req, ev, "main-s1.jsonl")
            self.assertFalse((ev / ("main-s1.jsonl" + gpm.CHALLENGE_SUFFIX)).exists())

    def test_r2_A3_a_hard_linked_evidence_file_is_not_read(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp)
            appr = tmp / "approved"
            appr.mkdir()
            try:
                os.link(ev / "main-s1.jsonl", appr / "main-s1.jsonl")
            except OSError:
                self.skipTest("this host cannot create hard links")
            out = tmp / "o.json"
            self.assertEqual(cli.run_quiet(cli.argv(tmp, req, ev, out))[0], 1)
            self.assertNotIn((1, "cold"), _rows(json.loads(out.read_text())))

    def test_r2_A4_a_duplicate_key_line_still_claims_and_voids(self):
        raw = b'{"kind":"session","requested_scale":1}\n{"kind":"phase","phase":"cold","seq":2,"seq":2}\n'
        rows, refusals = assemble(good_world(), other_claims=[gpm.claims_from_raw(raw)])
        self.assertNotIn((1, "cold"), {(r["scale"], r["mode"]) for r in rows})
        self.assertIn("DUPLICATE", {r["code"] for r in refusals})

    def test_r2_A5_an_upper_case_or_unknown_evidence_name_is_refused_not_skipped(self):
        cli = _cli()
        for name in ("MAIN-S1-2.JSONL", "main-s1-2.Jsonl", "notes.txt"):
            with tempfile.TemporaryDirectory() as t:
                tmp = Path(t)
                req, ev = cli.setup_request(tmp)
                (ev / name).write_bytes(find(good_world(), "main-s1.jsonl").render())
                out = tmp / "o.json"
                self.assertEqual(cli.run_quiet(cli.argv(tmp, req, ev, out))[0], 1, name)
                self.assertNotIn((1, "cold"), _rows(json.loads(out.read_text())), name)

    def test_r2_A6_request_attempt_and_cases_are_validated(self):
        cli = _cli()
        for plan in ({"attempt": None, "cases": ["mesh"]}, {"attempt": 1, "cases": ["mesh"]},
                     {"attempt": None, "cases": ["preview"]}, {"attempt": True, "cases": ["preview"]},
                     {"attempt": 4, "cases": ["preview"]}, {"attempt": 1, "cases": ["preview", "preview"]},
                     {"attempt": 1, "cases": "preview"}, {"attempt": 1, "cases": ["preview", "x"]}):
            with tempfile.TemporaryDirectory() as t:
                tmp = Path(t)
                req, ev = cli.setup_request(tmp, world=[])
                (req / "request.json").write_text(json.dumps(dict({"source": BINDING["source"], "host": "bachelor"},
                                                                  **plan)))
                world = good_world()
                cli.challenge(req, ev, world)
                for s in world:
                    (ev / s.name).write_bytes(s.render())
                out = tmp / "o.json"
                self.assertEqual(cli.run_quiet(cli.argv(tmp, req, ev, out))[0], 1, plan)
                self.assertEqual(json.loads(out.read_text())["preview"], [], plan)
                with self.assertRaises(gpm.Refusal, msg=str(plan)):
                    gpm.issue_challenge(req, tmp / "ev2", "main-s1.jsonl")


class ChallengeTests(unittest.TestCase):
    def test_r2_A8_a_failed_challenge_write_leaves_a_clean_retry(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp, world=[])
            real_fdopen = os.fdopen

            class Full:
                def __init__(self, fh):
                    self.fh = fh

                def __enter__(self):
                    return self

                def __exit__(self, *exc):
                    self.fh.close()
                    return False

                def write(self, data):
                    raise OSError(28, "No space left on device")

            with mock.patch.object(gpm.os, "fdopen", lambda fd, *a, **k: Full(real_fdopen(fd, *a, **k))):
                with self.assertRaises(OSError):
                    gpm.issue_challenge(req, ev, "main-s1.jsonl")
            self.assertFalse((ev / ("main-s1.jsonl" + gpm.CHALLENGE_SUFFIX)).exists())
            nonce = gpm.issue_challenge(req, ev, "main-s1.jsonl")
            self.assertRegex(nonce, r"^[0-9a-f]{32}$")

    def test_r2_A9_evidence_that_appears_while_issuing_withdraws_the_challenge(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp, world=[])
            real_open = os.open

            def racing_open(path, flags, mode=0o777):
                fd = real_open(path, flags, mode)
                (ev / "main-s1.jsonl").write_bytes(b"{}\n")
                return fd

            with mock.patch.object(gpm.os, "open", racing_open):
                with self.assertRaises(gpm.Refusal) as ctx:
                    gpm.issue_challenge(req, ev, "main-s1.jsonl")
            self.assertEqual(ctx.exception.code, "LATE_CHALLENGE")
            self.assertFalse((ev / ("main-s1.jsonl" + gpm.CHALLENGE_SUFFIX)).exists())


class SessionBindingTests(unittest.TestCase):
    def test_r2_A10_the_no_readback_arm_is_its_own_process(self):
        world = [s for s in good_world() if s.name != "noreadback-s1.jsonl"]
        m = find(world, "main-s1.jsonl")
        m.events.pop()          # the end record
        m.seq -= 1
        m.phase("no-readback")
        for f in (30, 31, 32):
            m.present(A, f, 1, route=gpm.NO_READBACK_ROUTE, basis=gpm.NO_READBACK_BASIS)
        m.end()
        rows, refusals = assemble(world)
        self.assertNotIn((1, "no-readback"), {(r["scale"], r["mode"]) for r in rows})

    def test_r2_A10_a_no_readback_process_starts_from_zero_and_owns_its_pid(self):
        for mutate in ("counters", "pid"):
            world = good_world()
            n = find(world, "noreadback-s2.jsonl")
            if mutate == "counters":
                n.processing = n.capture = 7
                for e in n.events:
                    if "processing_readbacks" in e:
                        e["processing_readbacks"] = e["capture_readbacks"] = 7
            else:
                n.head["pid"] = find(world, "main-s2.jsonl").head["pid"]
            rows, _ = assemble(world)
            self.assertNotIn((2, "no-readback"), {(r["scale"], r["mode"]) for r in rows}, mutate)

    def test_r2_A11_operator_names_and_drive_relative_values_never_reach_a_refusal(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            world = good_world()
            leak = Session(1, 4242, "customer-project-17.jsonl")
            leak.open(A)
            leak.phase("cold")
            leak.present(A, 10, 1, route="C:client-notes.txt")
            leak.end()
            req, ev = cli.setup_request(tmp, world + [leak])
            out = tmp / "o.json"
            code, err = cli.run_quiet(cli.argv(tmp, req, ev, out))
            self.assertEqual(code, 1)
            text = out.read_text() + err
            self.assertNotIn("customer-project", text)
            self.assertNotIn("client-notes", text)
            self.assertNotIn("C:client", text)
        self.assertEqual(gpm._show("C:client-notes.txt"), "<str>")
        self.assertEqual(gpm._show("notes.txt"), "<str>")

    def test_r2_A12_the_clip_token_binds_the_verified_content_not_a_header_prefix(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            other = CLIP_A_BYTES + b"\x78"           # same MLVI block, another continuation
            (tmp / "a.bin").write_bytes(CLIP_A_BYTES)
            (tmp / "a2.bin").write_bytes(other)
            table2 = {"clips": {"M16-1243": ((len(other), hashlib.sha256(other).hexdigest(), ""),)}}
            one = gpm.verified_clip("M16-1243", [tmp / "a.bin"], FOOTAGE_TABLE)["token"]
            two = gpm.verified_clip("M16-1243", [tmp / "a2.bin"], table2)["token"]
            self.assertNotEqual(one, two)
            self.assertEqual(one, A)


class ConsentShapeTests(unittest.TestCase):
    def test_r2_A13_a_null_record_or_a_date_only_timestamp_is_refused(self):
        registry = gpm.committed_consent()
        rec = next(r for r in registry["records"] if r["venue"] == "bachelor" and r["clipId"] == "M16-1243")
        with self.assertRaises(gpm.Refusal):
            gpm.require_consent(dict(registry, records=[rec, None]), "bachelor", "M16-1243")
        with self.assertRaises(gpm.Refusal):
            gpm.require_consent(dict(registry, records=[dict(rec, recordedUtc="2026-12-14")]), "bachelor", "M16-1243")


if __name__ == "__main__":
    unittest.main()
