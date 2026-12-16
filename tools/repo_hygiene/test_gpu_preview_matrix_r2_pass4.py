"""GPU-PREVIEW-MATRIX-PRODUCER-1 r2, pass 4: each test feeds the `input` of one finding of adversary pass
review-adversary-GPU-PREVIEW-MATRIX-PRODUCER-1-r2-e5c66c9c (A1..A12) and fails on e5c66c9c6.

Destructive inputs are aimed at temporary copies (a throwaway git repository and worktree), never at the checkout.
"""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools.repo_hygiene import gpu_preview_matrix as gpm
from tools.repo_hygiene import test_gpu_preview_matrix as base
from tools.repo_hygiene.test_gpu_preview_matrix import A, Session, assemble, find, good_world, renumber


def _cli():
    return base.CommandLineTests("test_end_to_end")


def _rows(rows):
    return {(r["scale"], r["mode"]) for r in rows}


def _git(*args, cwd):
    subprocess.run(["git", *args], cwd=str(cwd), check=True, stdin=subprocess.DEVNULL,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=gpm._git_env(), creationflags=gpm._NO_WINDOW)


class OutputTests(unittest.TestCase):
    def test_p4_A1_the_git_dir_and_common_dir_of_a_linked_worktree_are_inputs(self):
        if shutil.which("git") is None:
            self.skipTest("git is not on PATH")
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp)
            main = tmp / "main"
            main.mkdir()
            _git("init", "-q", cwd=main)
            (main / "f.txt").write_text("x")
            _git("add", "f.txt", cwd=main)
            _git("-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "-m", "x", cwd=main)
            _git("worktree", "add", "-q", "--detach", str(tmp / "linked"), cwd=main)
            linked = tmp / "linked"
            git_dir = Path(subprocess.check_output(["git", "rev-parse", "--absolute-git-dir"], cwd=str(linked),
                                                   text=True, env=gpm._git_env(), stdin=subprocess.DEVNULL,
                                                   creationflags=gpm._NO_WINDOW).strip())
            common = main / ".git"
            with mock.patch.object(gpm, "REPO", linked):
                for out in (git_dir / "HEAD", common / "config"):
                    before = out.read_bytes()
                    code, _ = cli.run_quiet(cli.argv(tmp, req, ev, out))
                    self.assertEqual(code, 1, out.name)
                    self.assertEqual(out.read_bytes(), before, out.name)

    def test_p4_A2_the_lock_does_not_depend_on_the_temp_directory(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp)
            (tmp / "temp-one").mkdir()
            (tmp / "temp-two").mkdir()
            out = tmp / "shared" / "matrix.json"
            real_publish = gpm.publish
            seen = {}

            def interleaved(real_out, *args, **kwargs):
                if "b" not in seen:
                    seen["b"] = None
                    with mock.patch.object(gpm.tempfile, "gettempdir", lambda: str(tmp / "temp-two")):
                        seen["b"] = cli.run_quiet(cli.argv(tmp, req, ev, out))
                return real_publish(real_out, *args, **kwargs)

            with mock.patch.object(gpm.tempfile, "gettempdir", lambda: str(tmp / "temp-one")), \
                    mock.patch.object(gpm, "publish", interleaved):
                code_a, _ = cli.run_quiet(cli.argv(tmp, req, ev, out))
            self.assertEqual(code_a, 0)
            self.assertEqual(seen["b"][0], 1)
            self.assertIn("OUTPUT_LOCKED", seen["b"][1])

    def test_p4_A3_an_output_directory_redirected_after_the_check_is_not_published_into(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp)
            before = (req / "request.json").read_bytes()
            slot = tmp / "slot"
            slot.mkdir()
            out = slot / "request.json"
            real_load = gpm.load_binding

            def redirect(request):
                result = real_load(request)
                try:
                    slot.rename(tmp / "slot-moved")
                except OSError:
                    return result          # the directory is held open by the run: nothing can be redirected
                try:
                    import _winapi
                    _winapi.CreateJunction(str(req), str(slot))
                except (ImportError, OSError):
                    os.symlink(req, slot, target_is_directory=True)
                return result

            with mock.patch.object(gpm, "load_binding", redirect):
                cli.run_quiet(cli.argv(tmp, req, ev, out))
            self.assertEqual((req / "request.json").read_bytes(), before)


class EvidenceTests(unittest.TestCase):
    def test_p4_A4_main_modes_of_one_scale_come_from_one_process(self):
        world = good_world()
        m = find(world, "main-s1.jsonl")
        cut = next(i for i, e in enumerate(m.events) if e.get("phase") == "seek")
        tail = m.events[cut:-1]
        m.events = m.events[:cut]
        m.add(kind="end", processing_readbacks=tail[0]["processing_readbacks"],
              capture_readbacks=tail[0]["capture_readbacks"])
        renumber(m)
        m2 = Session(1, 703, "main-s1-2.jsonl")
        m2.open(A)
        for e in tail:
            e = dict(e)
            e.pop("seq", None)
            m2.add(**e)
        m2.add(kind="end", processing_readbacks=99, capture_readbacks=0)
        next(e for e in m2.events if e["kind"] == "seek")["request_serial"] = 0
        rows, refusals = assemble(world + [m2])
        self.assertTrue({(1, "seek"), (1, "pause"), (1, "aba")} - _rows(rows))

    def test_p4_A5_a_pid_reported_twice_voids_and_a_digest_is_unique_across_files(self):
        world = good_world()
        find(world, "main-s2.jsonl").head["pid"] = find(world, "main-s1.jsonl").head["pid"]
        rows, _ = assemble(world)
        self.assertLess(len(rows), 24)
        world = good_world()
        first = base.presents(find(world, "main-s2.jsonl"), "seek")[0]
        find(world, "main-s2.jsonl").head["pid"] = 9102
        first["digest"]["sha256"] = base.presents(find(world, "main-s1.jsonl"), "cold")[0]["digest"]["sha256"]
        rows, _ = assemble(world)
        self.assertLess(len(rows), 24)

    def test_p4_A5_an_unparsable_file_still_reports_its_pid(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            extra = Session(2, find(good_world(), "noreadback-s1.jsonl").head["pid"], "main-s2-2.jsonl")
            extra.head["unexpected"] = True
            extra.open(A)
            extra.phase("cold")
            extra.present(A, 10, 2)
            extra.end()
            req, ev = cli.setup_request(tmp, good_world() + [extra])
            out = tmp / "o.json"
            cli.run_quiet(cli.argv(tmp, req, ev, out))
            self.assertNotIn((1, "no-readback"), {(r["scale"], r["mode"]) for r in json.loads(out.read_text())["preview"]})

    def test_p4_A6_a_challenge_named_directory_or_orphan_is_refused(self):
        cli = _cli()
        for kind in ("dir", "orphan"):
            with tempfile.TemporaryDirectory() as t:
                tmp = Path(t)
                req, ev = cli.setup_request(tmp)
                entry = ev / ("main-s4-2.jsonl" + gpm.CHALLENGE_SUFFIX)
                if kind == "dir":
                    entry.mkdir()
                else:
                    entry.write_text("{}")
                out = tmp / "o.json"
                self.assertEqual(cli.run_quiet(cli.argv(tmp, req, ev, out))[0], 1, kind)

    def test_p4_A7_a_challenge_from_another_request_instance_does_not_verify(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            one, two = tmp / "root-one", tmp / "root-two"
            one.mkdir()
            two.mkdir()
            req1, ev1 = cli.setup_request(one)
            req2, ev2 = cli.setup_request(two, world=[])
            for p in ev1.iterdir():
                shutil.copyfile(p, ev2 / p.name)
            shutil.copyfile(one / "a.bin", two / "a.bin")
            out = tmp / "o.json"
            self.assertEqual(cli.run_quiet(cli.argv(two, req2, ev2, out))[0], 1)

    def test_p4_A9_deep_nesting_is_a_typed_refusal(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp)
            out = tmp / "o.json"
            real_loads = gpm.json.loads

            def deep(text, *a, **k):
                if '"kind": "present"' in text:
                    raise RecursionError("maximum recursion depth exceeded")
                return real_loads(text, *a, **k)

            with mock.patch.object(gpm.json, "loads", deep):
                code, err = cli.run_quiet(cli.argv(tmp, req, ev, out))
            self.assertEqual(code, 1)
            doc = json.loads(out.read_text())
            self.assertEqual(doc["preview"], [])
            self.assertNotIn("Traceback", err)

    def test_p4_A10_a_challenge_refusal_keeps_its_reason_and_is_isolated(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp)
            ch = ev / ("main-s2.jsonl" + gpm.CHALLENGE_SUFFIX)
            doc = json.loads(ch.read_text())
            doc["binding_sha256"] = "0" * 64
            ch.write_text(json.dumps(doc))
            out = tmp / "o.json"
            self.assertEqual(cli.run_quiet(cli.argv(tmp, req, ev, out))[0], 1)
            result = json.loads(out.read_text())
            self.assertIn("STALE_EVIDENCE", {r["code"] for r in result["refusals"] if r.get("session") == "main-s2.jsonl"})
            self.assertEqual(len(result["preview"]), 19)
            real_open = open

            class FailsOnRead:
                def __init__(self, fh):
                    self.fh = fh

                def __enter__(self):
                    return self

                def __exit__(self, *exc):
                    self.fh.close()
                    return False

                def fileno(self):
                    return self.fh.fileno()

                def read(self, *a):
                    raise OSError(23, "read failed after the open and identity check")

            def failing_read(path, *a, **k):
                fh = real_open(path, *a, **k)
                if str(path).endswith("main-s4.jsonl" + gpm.CHALLENGE_SUFFIX):
                    return FailsOnRead(fh)
                return fh

            with mock.patch("builtins.open", failing_read):
                cli.run_quiet(cli.argv(tmp, req, ev, out))
            result = json.loads(out.read_text())
            self.assertGreater(len(result["preview"]), 0)

    def test_p4_A12_a_readback_route_needs_counted_readbacks(self):
        world = good_world()
        m = find(world, "main-s1.jsonl")
        for e in m.events:
            if "processing_readbacks" in e:
                e["processing_readbacks"] = 0
        rows, _ = assemble(world)
        self.assertNotIn((1, "cold"), _rows(rows))


class ChallengeAndReadTests(unittest.TestCase):
    def test_p4_A8_a_failed_fsync_with_a_stuck_cleanup_still_leaves_a_clean_retry(self):
        cli = _cli()
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = cli.setup_request(tmp, world=[])
            with mock.patch.object(gpm.os, "fsync", side_effect=OSError(112, "disk full")), \
                    mock.patch.object(gpm.os, "unlink", side_effect=PermissionError(32, "sharing violation")):
                with self.assertRaises(OSError):
                    gpm.issue_challenge(req, ev, "main-s1.jsonl")
            self.assertFalse((ev / ("main-s1.jsonl" + gpm.CHALLENGE_SUFFIX)).exists())
            # r6 A9: the stuck staging file is another issue's as far as a retry can tell, so the retry refuses by
            # name until it is removed, and then issues
            with self.assertRaises(gpm.Refusal) as caught:
                gpm.issue_challenge(req, ev, "main-s1.jsonl")
            self.assertEqual(caught.exception.code, "STAGING_LEFTOVER")
            for p in [p for p in ev.iterdir() if p.name.endswith(".issuing")]:
                p.unlink()
            self.assertRegex(gpm.issue_challenge(req, ev, "main-s1.jsonl"), r"^[0-9a-f]{32}$")

    def test_p4_A11_a_part_is_held_open_across_the_content_gate(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            src = tmp / "source"
            src.mkdir()
            (src / "a.bin").write_bytes(base.CLIP_A_BYTES)
            gate = gpm._gates_module()
            real_verify = gate.verify
            moved = {}

            def swapping_verify(clip_id, parts, table=None):
                try:
                    src.rename(tmp / "source-moved")
                    moved["yes"] = True
                except OSError:
                    moved["yes"] = False
                return real_verify(clip_id, parts, table=table)

            with mock.patch.object(gate, "verify", swapping_verify):
                try:
                    gpm.verified_clip("M16-1243", [src / "a.bin"], base.FOOTAGE_TABLE)
                    ok = True
                except gpm.Refusal:
                    ok = False
            self.assertFalse(moved["yes"] and ok)
            if os.name == "nt":
                self.assertFalse(moved["yes"], "the part's directory must be pinned while the gate reads it")


if __name__ == "__main__":
    unittest.main()
