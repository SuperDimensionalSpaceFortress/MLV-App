"""GPU-PREVIEW-MATRIX-PRODUCER-1 r6: review-adversary-GPU-PREVIEW-MATRIX-PRODUCER-1-r6-71fdc226 (A1-A12).

Each test feeds the `input` of one finding. The POSIX branch is driven on any host by reporting a non-Windows os.name,
as r4 and r5 do.
"""
from __future__ import annotations

import contextlib
import errno
import hashlib
import io
import os
import tempfile
import types
import unittest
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


def _swap_name(which):
    return "rename" if which == "host" and os.name == "nt" else "replace"


class WithdrawalTests(unittest.TestCase):
    def test_r6_A1_an_evidence_directory_moved_after_the_publish_is_a_failed_withdrawal(self):
        for which in PLATFORMS:
            with self.subTest(platform=which), tempfile.TemporaryDirectory() as t:
                req, ev = _cli().setup_request(Path(t), world=[])
                moved = os.path.join(t, "evidence-old")
                swap = _swap_name(which)
                real = getattr(os, swap)

                def publish_then_swap(src, dst):
                    real(src, dst)
                    os.rename(ev, moved)
                    ev.mkdir()

                with _platform(which), mock.patch.object(gpm.os, swap, publish_then_swap):
                    with self.assertRaises(gpm.Refusal) as caught:
                        gpm.issue_challenge(req, ev, SESSION)
                self.assertEqual(caught.exception.code, "CLAIM_NOT_WITHDRAWN")
                self.assertTrue(os.path.lexists(os.path.join(moved, SESSION + gpm.CHALLENGE_SUFFIX)))

    def test_r6_A2_an_interrupt_in_the_instant_the_name_appears_withdraws_it(self):
        for which in PLATFORMS:
            with self.subTest(platform=which), tempfile.TemporaryDirectory() as t:
                req, ev = _cli().setup_request(Path(t), world=[])
                path = ev / (SESSION + gpm.CHALLENGE_SUFFIX)
                if which == "posix":
                    real = os.open

                    def interrupted(p, flags, mode=0o777):
                        fd = real(p, flags, mode)
                        if os.fspath(p).endswith(gpm.CHALLENGE_SUFFIX):
                            os.close(fd)
                            raise KeyboardInterrupt      # the name exists; the issuer has not recorded it yet
                        return fd

                    patch = mock.patch.object(gpm.os, "open", interrupted)
                else:
                    swap = _swap_name(which)
                    real = getattr(os, swap)

                    def renamed_then_interrupted(src, dst):
                        real(src, dst)
                        raise KeyboardInterrupt

                    patch = mock.patch.object(gpm.os, swap, renamed_then_interrupted)
                with _platform(which), patch:
                    with self.assertRaises(KeyboardInterrupt):
                        gpm.issue_challenge(req, ev, SESSION)
                self.assertFalse(os.path.lexists(path), "the challenge name outlived the interrupt")
                self.assertEqual(sorted(p.name for p in ev.iterdir() if p.name.endswith(".issuing")), [])

    def test_r6_A2_a_challenge_of_another_issuer_is_never_withdrawn_by_this_one(self):
        for which in PLATFORMS:
            with self.subTest(platform=which), tempfile.TemporaryDirectory() as t:
                req, ev = _cli().setup_request(Path(t), world=[])
                path = ev / (SESSION + gpm.CHALLENGE_SUFFIX)
                if which == "posix":
                    real_open = os.open

                    def other_issuer_first(p, flags, mode=0o777):
                        if os.fspath(p).endswith(gpm.CHALLENGE_SUFFIX):
                            path.write_text('{"another": "issuer"}\n')     # the name is taken before the claim
                        return real_open(p, flags, mode)

                    patch = mock.patch.object(gpm.os, "open", other_issuer_first)
                else:
                    real_rename = getattr(os, _swap_name(which))

                    def other_issuer_first(src, dst):
                        path.write_text('{"another": "issuer"}\n')         # the name is taken before the rename
                        return real_rename(src, dst)

                    patch = mock.patch.object(gpm.os, _swap_name(which), other_issuer_first)
                with _platform(which), patch:
                    with self.assertRaises((gpm.Refusal, OSError)):
                        gpm.issue_challenge(req, ev, SESSION)
                self.assertEqual(path.read_text(), '{"another": "issuer"}\n')

    def test_r6_A9_a_staging_file_of_another_issue_is_never_removed(self):
        for which in PLATFORMS:
            with self.subTest(platform=which), tempfile.TemporaryDirectory() as t:
                req, ev = _cli().setup_request(Path(t), world=[])
                live = ev / ("." + SESSION + ".live.issuing")
                live.write_bytes(b"another issuer is writing this")
                with _platform(which):
                    with self.assertRaises(gpm.Refusal) as caught:
                        gpm.issue_challenge(req, ev, SESSION)
                self.assertEqual(caught.exception.code, "STAGING_LEFTOVER")
                self.assertEqual(live.read_bytes(), b"another issuer is writing this")
                self.assertFalse(os.path.lexists(ev / (SESSION + gpm.CHALLENGE_SUFFIX)))
                live.unlink()
                with _platform(which):
                    gpm.issue_challenge(req, ev, SESSION)


class CensusTests(unittest.TestCase):
    def test_r6_A3_a_session_routed_away_by_an_earlier_check_still_counts_in_the_census(self):
        world = good_world()
        s2 = find(world, "main-s2.jsonl")
        s2.head["pid"] = find(world, "main-s4.jsonl").head["pid"]            # SHARED_PROCESS for s2 and s4
        base.presents(s2, "seek")[0]["digest"]["sha256"] = base.presents(find(world, "main-s1.jsonl"), "cold")[0][
            "digest"]["sha256"]
        rows, refusals = assemble(world)
        refused = {r.get("session") for r in refusals if r.get("code") == "UNCHANGED_IMAGE"}
        self.assertIn("main-s1.jsonl", refused, refusals)
        self.assertNotIn((1, "cold"), {(r["scale"], r["mode"]) for r in rows})

    def test_r6_A3_a_malformed_event_of_a_refused_session_does_not_break_the_census(self):
        sessions = [{"name": "a", "events": [{"kind": "present"}, {"kind": "present", "digest": None},
                                             {"kind": "present", "digest": {"sha256": 5}, "clip": "a", "frame": 1},
                                             {"kind": "present", "digest": {"sha256": "0"}, "clip": "a", "frame": 1}]},
                    {"name": "b", "events": [{"kind": "present", "digest": {"sha256": "0"}, "clip": "a", "frame": 2}]}]
        self.assertEqual(gpm._census_conflicts(sessions), {"a", "b"})

    def test_r6_A5_an_orphan_challenge_adds_no_pid_for_a_file_that_does_not_exist(self):
        with tempfile.TemporaryDirectory() as t:
            world = good_world()
            req, ev = _cli().setup_request(Path(t), world)
            (ev / ("main-s4-2.jsonl" + gpm.CHALLENGE_SUFFIX)).write_text("{}")
            sessions, refusals, other_claims, other_pids = gpm._read_sessions(ev)
            self.assertEqual(other_pids, [])
            self.assertTrue(any(r.get("code") == "ORPHAN_CHALLENGE" for r in refusals))
            rows, _ = gpm.assemble(sessions, base.BINDING, "bachelor", base.CLIPS, base.nonces(world), other_claims,
                                   other_pids)
            self.assertEqual(sum(1 for r in rows if r["mode"] == "no-readback"), 4)

    def test_r6_A4_the_pid_of_a_malformed_file_is_the_pid_of_its_session_record(self):
        extra = base.Session(1, 202, "main-s1-2.jsonl")
        extra.open(A)
        extra.phase("cold")
        extra.present(A, 10)
        extra.end()
        raw = b'{"pid":999}\n' + extra.render()
        self.assertEqual(gpm._pid_from_raw(raw), 202)
        self.assertIsNone(gpm._pid_from_raw(raw + extra.render()))        # two session records: no single identity
        self.assertIsNone(gpm._pid_from_raw(b'{"pid":999}\n'))            # no session record at all
        self.assertIsNone(gpm._pid_from_raw(b"\xff\n"))
        self.assertEqual(gpm._pid_from_raw(extra.render()), 202)


class EvidenceFreshnessTests(unittest.TestCase):
    def _run(self, mutate):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp)
            out = tmp / "out" / "preview-matrix.json"
            real = gpm.assemble

            def assemble_then_change(*a, **k):
                result = real(*a, **k)
                mutate(tmp, req, ev)
                return result

            with mock.patch.object(gpm, "assemble", assemble_then_change):
                code, err = cli.run_quiet(cli.argv(tmp, req, ev, out))
            import json
            doc = json.loads(out.read_text()) if out.exists() else None
            return code, err, doc

    def test_r6_A6_a_second_claimant_that_appears_before_the_publish_refuses_the_run(self):
        def add_claimant(tmp, req, ev):
            extra = base.Session(1, 999, "main-s1-2.jsonl")
            extra.open(A)
            extra.phase("cold")
            extra.present(A, 10)
            extra.end()
            (ev / extra.name).write_bytes(extra.render())
            _cli().challenge(req, ev, [extra])

        code, err, doc = self._run(add_claimant)
        self.assertEqual(code, 1, err)
        self.assertNotEqual((doc or {}).get("status"), "measured")
        self.assertIn("EVIDENCE_CHANGED", err)

    def test_r6_A6_an_edited_session_file_is_a_change_too(self):
        def edit(tmp, req, ev):
            path = ev / "main-s1.jsonl"
            path.write_bytes(path.read_bytes() + b" ")

        code, err, doc = self._run(edit)
        self.assertEqual(code, 1, err)
        self.assertIn("EVIDENCE_CHANGED", err)

    def test_r6_A6_an_unchanged_directory_still_measures(self):
        code, err, doc = self._run(lambda tmp, req, ev: None)
        self.assertEqual((code, doc["status"]), (0, "measured"), err)

    def test_r6_A6_the_input_census_is_taken_again_under_the_lock(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp)
            out = tmp / "out" / "preview-matrix.json"
            real = gpm.implicit_inputs
            with mock.patch.object(gpm, "implicit_inputs", side_effect=real) as spy:
                self.assertEqual(cli.run_quiet(cli.argv(tmp, req, ev, out))[0], 0)
            self.assertEqual(spy.call_count, 2)


class GitDirsTests(unittest.TestCase):
    def test_r6_A7_a_separator_inside_a_directory_name_is_not_a_line_break(self):
        text = "C:/fixture/worktrees/lane\nC:/fixture/common\u2028store\n"
        with mock.patch.object(gpm.subprocess, "check_output", return_value=text):
            found = gpm._git_dirs(gpm.REPO)
        self.assertEqual(len(found), 2)
        self.assertTrue(str(found[1]).endswith("common\u2028store"), found)

    def test_r6_A7_git_must_name_exactly_two_directories(self):
        for text in ("a\n", "a\nb\nc\n", "a\n\nb\n", ""):
            with self.subTest(text=text), mock.patch.object(gpm.subprocess, "check_output", return_value=text):
                with self.assertRaises(gpm.Refusal):
                    gpm._git_dirs(gpm.REPO)


class RequestInstanceTests(unittest.TestCase):
    def test_r6_A8_two_directories_that_differ_only_in_case_are_two_requests(self):
        def fake_stat(path, *a, **k):
            return types.SimpleNamespace(st_dev=7, st_ino=11 if str(path).endswith("Run") else 12)

        lower = lambda s: s.lower()          # what a case-insensitive host's normcase does
        with mock.patch.object(Path, "resolve", lambda self, *a, **k: self), \
                mock.patch.object(gpm.os.path, "normcase", lower), mock.patch.object(gpm.os, "stat", fake_stat):
            self.assertNotEqual(gpm.request_instance(Path("C:/state/Run")), gpm.request_instance(Path("C:/state/run")))

    def test_r6_A8_one_directory_spelled_two_ways_is_one_request(self):
        with tempfile.TemporaryDirectory() as t:
            req = Path(t) / "request"
            req.mkdir()
            self.assertEqual(gpm.request_instance(req), gpm.request_instance(Path(t) / "request" / ".." / "request"))
            other = Path(t) / "other"
            other.mkdir()
            self.assertNotEqual(gpm.request_instance(req), gpm.request_instance(other))


class ProtectedDirectoryTests(unittest.TestCase):
    def test_r6_A12_nothing_under_approved_is_listed_or_stat_ed_before_the_refusal(self):
        cli = _cli()
        for victim in ("evidence", "request"):
            with self.subTest(victim=victim), tempfile.TemporaryDirectory() as t:
                tmp = Path(t)
                req, ev = cli.setup_request(tmp)
                approved = tmp / "approved" / "bachelor"
                approved.mkdir(parents=True)
                for name in ("main-s1.jsonl", "request.json", "binding.json"):
                    (approved / name).write_bytes(b"x")
                seen = []
                real_iter, real_stat = Path.iterdir, gpm._stat_or_none

                def spy_iter(self):
                    seen.append(str(self))
                    return real_iter(self)

                def spy_stat(p):
                    seen.append(str(p))
                    return real_stat(p)

                out = tmp / "o" / "m.json"
                argv = cli.argv(tmp, approved if victim == "request" else req, approved if victim == "evidence" else ev,
                                out)
                with mock.patch.object(Path, "iterdir", spy_iter), mock.patch.object(gpm, "_stat_or_none", spy_stat):
                    self.assertEqual(cli.run_quiet(argv)[0], 1)
                touched = [s for s in seen if "approved" in s.lower() and s.lower().endswith(
                    ("main-s1.jsonl", "request.json", "binding.json"))]
                self.assertEqual(touched, [])
                import json
                self.assertEqual(json.loads(out.read_text())["status"], "refused")


class AdvisoryTests(unittest.TestCase):
    def test_r6_A10_a_carriage_return_in_the_stream_is_not_the_wire_format(self):
        s = base.Session(1, 101, "main-s1.jsonl")
        s.open(A)
        s.phase("cold")
        s.present(A, 10)
        s.end()
        raw = s.render()
        gpm.parse_session("main-s1.jsonl", raw)
        for crlf in (raw.replace(b"\n", b"\r\n", 1), raw.replace(b"\n", b" \n", 1)):
            with self.assertRaises(gpm.Refusal) as caught:
                gpm.parse_session("main-s1.jsonl", crlf)
            self.assertEqual(caught.exception.code, "BAD_EVIDENCE")

    def test_r6_A11_a_lock_that_cannot_be_opened_is_the_typed_lock_refusal(self):
        with tempfile.TemporaryDirectory() as t:
            out = Path(t) / "matrix.json"
            real = os.open

            def sharing_violation(p, flags, mode=0o777):
                if os.fspath(p).endswith(".lock"):
                    raise PermissionError(errno.EACCES, "sharing violation")
                return real(p, flags, mode)

            with mock.patch.object(gpm.os, "open", sharing_violation):
                with self.assertRaises(gpm.Refusal) as caught:
                    with gpm.output_lock(out):
                        pass
            self.assertEqual(caught.exception.code, "OUTPUT_LOCKED")


if __name__ == "__main__":
    unittest.main()
