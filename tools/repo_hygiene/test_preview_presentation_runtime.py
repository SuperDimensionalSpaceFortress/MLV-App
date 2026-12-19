"""GPU-PREVIEW-PRESENTATION-RUNTIME-1: the matrix producer consumes the app's own evidence writer output.

The sessions under tests/fixtures/preview_evidence/ are written by tests/console/preview_evidence_fixture.exe, which
links platform/qt/PreviewPresentationEvidence.cpp unchanged (the writer MainWindow and GpuDisplayWindow call) and
drives it through scripted presentation orders: facts before paint and paint before facts, clip switches with their
request-serial boundaries, a superseded serial, a paint that never comes, a failed GPU digest, readbacks. The pixels
are a deterministic stand-in (pixels_for below mirrors the fixture); on a venue the presenter digests the frame it
drew on the GPU. Nothing here plays a clip or reads footage: the clips are synthetic MLV headers, as in
test_gpu_preview_matrix.py.

With MLVAPP_PREVIEW_EVIDENCE_FIXTURE pointing at a built fixture, test_fixture_regenerates_the_committed_sessions
re-runs it and requires byte-identical output (else that one test SKIPs; every other test reads the committed files).
Regenerate after a writer change:  py -3 -m tools.repo_hygiene.test_preview_presentation_runtime --regenerate
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from tools.repo_hygiene import gpu_preview_matrix as gpm
from tools.repo_hygiene import test_gpu_preview_matrix as base

ROOT = Path(__file__).resolve().parents[2]
GOLDEN = ROOT / "tests" / "fixtures" / "preview_evidence"
FIXTURE_ENV = "MLVAPP_PREVIEW_EVIDENCE_FIXTURE"

# Small synthetic clips: A is unstretched 64x36; B has RAWC sampling 3x5 (aspect 5/3), shown 60 x lround(24*1.6667).
CLIP_A_BYTES = base.header_bytes(64, 36, 1, 0, 1, 0, 0x1243)
CLIP_B_BYTES = base.header_bytes(60, 24, 3, 0, 1, 4, 0x1456)
CLIPS = {"A": base.clip_from(CLIP_A_BYTES, "M16-1243", "A"), "B": base.clip_from(CLIP_B_BYTES, "M16-1456", "B")}
A, B = CLIPS["A"]["token"], CLIPS["B"]["token"]
FOOTAGE_TABLE = {"clips": {
    "M16-1243": ((len(CLIP_A_BYTES), hashlib.sha256(CLIP_A_BYTES).hexdigest(), ""),),
    "M16-1456": ((len(CLIP_B_BYTES), hashlib.sha256(CLIP_B_BYTES).hexdigest(), ""),),
}}
BINDING = base.BINDING
SCENARIOS = {
    # scenario: (the one session it replaces, the refusal code it must cost, the cells it must cost)
    "stale-paint": ("main-s2.jsonl", "MISSED_PRESENT", "session"),
    "missing-paint": ("noreadback-s2.jsonl", "MISSED_PRESENT", "session"),
    "digest-failure": ("main-s2.jsonl", "SUBSTITUTE_IMAGE", (2, "cold")),
    "bad-aspect": ("main-s2.jsonl", "BAD_ASPECT", (2, "cold")),
    "readback": ("noreadback-s2.jsonl", "READBACK", (2, "no-readback")),
    "capture-readback": ("noreadback-s2.jsonl", "READBACK", (2, "no-readback")),
    "silent-fallback": ("main-s2.jsonl", "SILENT_FALLBACK", (2, "cold")),
    "gl-compute-claim": ("main-s2.jsonl", "SILENT_FALLBACK", (2, "cold")),
    "cross-clip": ("main-s2.jsonl", "CROSS_CLIP", "session"),
    "loop": ("main-s2.jsonl", "LOOPING", "session"),
    "truncated": ("main-s2.jsonl", "BAD_EVIDENCE", "load"),
    # every digest of the session is unavailable, so the producer's session-wide tail check sees them all as one
    # (absent) image and refuses the whole session before any cell is built
    "self-check-mismatch": ("main-s2.jsonl", "UNCHANGED_IMAGE", "session"),
    # r2 (adversary 58c1e858): A1 a frame the output validation downloaded; A2 a capture paint that never reached the
    # screen; A3 a session whose recon DLL was never resolved from the loaded module
    "validation-readback": ("noreadback-s2.jsonl", "READBACK", (2, "no-readback")),
    "offscreen-capture-failed": ("main-s2.jsonl", "MISSED_PRESENT", "session"),
    "dll-unresolved": ("main-s2.jsonl", "UNBOUND_BINARY", "session"),
    # r2 continuation (adversary 88dd8c7e A1): a paint outside the measured window -- before the phase opened, or a
    # held capture paint committed after intake stopped -- reaches its presentation as a typed unavailable digest
    "paint-before-window": ("main-s2.jsonl", "SUBSTITUTE_IMAGE", (2, "cold")),
    "paint-after-window": ("main-s2.jsonl", "SUBSTITUTE_IMAGE", (2, "aba")),
}


def fixture_args(out: Path, scenario: str) -> list[str]:
    return ["--out", str(out), "--scenario", scenario, "--source", base.SOURCE, "--exe", base.EXE, "--dll", base.DLL,
            "--host", "bachelor",
            "--clip-a", f"{A}:{CLIPS['A']['display_width']}x{CLIPS['A']['display_height']}",
            "--clip-b", f"{B}:{CLIPS['B']['display_width']}x{CLIPS['B']['display_height']}"]


def run_fixture(exe: str, out: Path, scenario: str) -> None:
    subprocess.run([exe] + fixture_args(out, scenario), check=True, timeout=120)


def load_dir(path: Path) -> list[dict]:
    return [gpm.load_session(p) for p in sorted(path.glob("*.jsonl"))]


def good_sessions() -> list[dict]:
    return load_dir(GOLDEN / "good")


def with_replaced(name: str, replacement: Path) -> list[dict]:
    sessions = [s for s in good_sessions() if s["name"] != name]
    return sessions + [gpm.load_session(replacement / name)]


def pixels_for(token: str, frame: int, actual: int, width: int, height: int) -> bytes:
    """Mirror of imageFor() in tests/console/preview_evidence_fixture.cpp (RGBA, top row first)."""
    seed = int.from_bytes(hashlib.sha256(f"{token}:{frame}:{actual}".encode()).digest()[:4], "big")
    out = bytearray()
    for y in range(height):
        for x in range(width):
            out += bytes(((x * 7 + y * 13 + seed) & 0xFF, ((x * 3) ^ (y * 5) ^ (seed >> 8)) & 0xFF,
                          (x + y + (seed >> 16)) & 0xFF, 0x7F))
    return bytes(out)


def presented_digest(rgba: bytes, width: int, height: int) -> str:
    """The definition mlvapp.presented-digest.v1 (GpuPresentedFrameDigest's two compute passes), written out here
    independently of the C++: SHA-256 per row over R,G,B,0xFF, then SHA-256(be32 w || be32 h || row digests)."""
    rows = b""
    for y in range(height):
        row = bytearray()
        for x in range(width):
            p = rgba[(y * width + x) * 4:(y * width + x) * 4 + 4]
            row += bytes((p[0], p[1], p[2], 0xFF))
        rows += hashlib.sha256(bytes(row)).digest()
    return hashlib.sha256(width.to_bytes(4, "big") + height.to_bytes(4, "big") + rows).hexdigest()


class WriterOutputTests(unittest.TestCase):
    def test_producer_proves_all_24_rows_from_the_writer_output(self):
        rows, refusals = gpm.assemble(good_sessions(), BINDING, "bachelor", CLIPS)
        self.assertEqual(refusals, [])
        self.assertEqual(len(rows), 24)
        base.check_preview(rows, base.pin_from(rows))
        aba = next(r for r in rows if r["mode"] == "aba" and r["scale"] == 4)
        self.assertEqual(aba["trace"], [f"{A}:10", f"{B}:10", f"{A}:10"])
        self.assertEqual((aba["display_width"], aba["display_height"]), (64, 36))
        nr8 = next(r for r in rows if r["mode"] == "no-readback" and r["scale"] == 8)
        self.assertEqual((nr8["actual_scale"], nr8["reason"], nr8["readbacks"], nr8["capture_readbacks"]),
                         (1, gpm.DECLARED_CLAMP, 0, 0))
        seek = next(r for r in rows if r["mode"] == "seek" and r["scale"] == 2)
        self.assertEqual((seek["actual_scale"], seek["reason"]), (1, gpm.DECLARED_CLAMP))

    def test_every_present_is_painted_under_its_own_serial_with_a_gpu_digest(self):
        for s in good_sessions():
            presents = [e for e in s["events"] if e["kind"] == "present"]
            self.assertTrue(presents, s["name"])
            for p in presents:
                self.assertEqual(p["painted_serial"], p["serial"])
                self.assertEqual(p["digest"]["basis"], "gpu_presented_digest")
                self.assertEqual(p["backend"], "cuda")
                self.assertEqual(p["route"], "texture_no_readback")

    def test_digests_follow_the_presented_digest_definition(self):
        clips = {A: CLIPS["A"], B: CLIPS["B"]}
        checked = 0
        for s in good_sessions():
            if s["name"] not in ("main-s2.jsonl", "noreadback-s8.jsonl"):
                continue
            for p in (e for e in s["events"] if e["kind"] == "present"):
                c = clips[p["clip"]]
                w, h = c["display_width"], c["display_height"]
                self.assertEqual((p["digest"]["width"], p["digest"]["height"]), (w, h))
                expect = presented_digest(pixels_for(p["clip"], p["frame"], p["actual_scale"], w, h), w, h)
                self.assertEqual(p["digest"]["sha256"], expect, f"{s['name']} serial {p['serial']}")
                checked += 1
        self.assertGreater(checked, 10)

    def test_the_digest_ignores_alpha_and_sees_one_changed_pixel(self):
        img = bytearray(pixels_for(A, 1, 1, 8, 4))
        ref = presented_digest(bytes(img), 8, 4)
        img[3] = 0x00
        self.assertEqual(presented_digest(bytes(img), 8, 4), ref)
        img[4 * 9] ^= 1
        self.assertNotEqual(presented_digest(bytes(img), 8, 4), ref)
        self.assertNotEqual(presented_digest(bytes(img[:4 * 8 * 2]), 8, 2), presented_digest(bytes(img[:4 * 8 * 2]), 16, 1))

    def test_session_identity_is_the_bound_request(self):
        for s in good_sessions():
            head = s["head"]
            self.assertEqual((head["source"], head["exe_sha256"], head["dll_sha256"], head["host"], head["loop"]),
                             (base.SOURCE, base.EXE, base.DLL, "bachelor", False))
        other = dict(BINDING, exe="c" * 64)
        rows, refusals = gpm.assemble(good_sessions(), other, "bachelor", CLIPS)
        self.assertEqual(rows, [])
        self.assertTrue(all(r["code"] in ("UNBOUND_BINARY", "MISSING") for r in refusals))


class FailureScenarioTests(unittest.TestCase):
    def assert_costs(self, scenario: str):
        name, code, cost = SCENARIOS[scenario]
        replacement = GOLDEN / scenario
        if cost == "load":
            with self.assertRaises(gpm.Refusal) as ctx:
                gpm.load_session(replacement / name)
            self.assertEqual(ctx.exception.code, code)
            return
        rows, refusals = gpm.assemble(with_replaced(name, replacement), BINDING, "bachelor", CLIPS)
        if cost == "session":
            hit = [r for r in refusals if r.get("session") == name]
            self.assertEqual([r["code"] for r in hit], [code], refusals)
        else:
            scale, mode = cost
            hit = [r for r in refusals if r.get("scale") == scale and r.get("mode") == mode]
            self.assertEqual([r["code"] for r in hit], [code], refusals)
            self.assertNotIn((scale, mode), {(r["scale"], r["mode"]) for r in rows})
        self.assertLess(len(rows), 24)

    def test_superseded_serial_is_written_unpainted_and_refused(self):
        self.assert_costs("stale-paint")
        s = gpm.load_session(GOLDEN / "stale-paint" / "main-s2.jsonl")
        unpainted = [e for e in s["events"] if e["kind"] == "present" and e["painted_serial"] != e["serial"]]
        self.assertEqual(len(unpainted), 1)
        self.assertEqual(unpainted[0]["painted_serial"], unpainted[0]["serial"] + 1)
        self.assertEqual(unpainted[0]["digest"]["basis"], "unavailable")

    def test_paint_that_never_came_is_written_and_refused(self):
        self.assert_costs("missing-paint")
        s = gpm.load_session(GOLDEN / "missing-paint" / "noreadback-s2.jsonl")
        last = [e for e in s["events"] if e["kind"] == "present"][-1]
        self.assertIsNone(last["painted_serial"])

    def test_failed_gpu_digest_is_never_substituted(self):
        self.assert_costs("digest-failure")

    def test_digest_off_the_aspect_rule(self):
        self.assert_costs("bad-aspect")

    def test_processing_readback_in_the_no_readback_arm(self):
        self.assert_costs("readback")
        s = gpm.load_session(GOLDEN / "readback" / "noreadback-s2.jsonl")
        self.assertEqual(s["events"][-1]["processing_readbacks"], 1)

    def test_capture_readback_in_the_no_readback_arm(self):
        self.assert_costs("capture-readback")

    def test_cpu_frame_without_its_reason(self):
        self.assert_costs("silent-fallback")

    def test_gl_compute_is_never_claimed_as_cuda(self):
        self.assert_costs("gl-compute-claim")
        s = gpm.load_session(GOLDEN / "gl-compute-claim" / "main-s2.jsonl")
        self.assertIn("gl-compute", {e.get("backend") for e in s["events"]})

    def test_stale_frame_of_the_old_clip_after_a_switch(self):
        self.assert_costs("cross-clip")

    def test_looping_session(self):
        self.assert_costs("loop")

    def test_session_without_its_end_record(self):
        self.assert_costs("truncated")

    def test_a_failed_digest_self_check_refuses_every_later_digest(self):
        self.assert_costs("self-check-mismatch")
        s = gpm.load_session(GOLDEN / "self-check-mismatch" / "main-s2.jsonl")
        digests = [e["digest"] for e in s["events"] if e["kind"] == "present"]
        self.assertTrue(digests)
        self.assertTrue(all(d["basis"] == "unavailable" and d["failure"] == "gpu_digest_self_check_mismatch"
                            for d in digests))

    def test_output_validation_download_is_never_no_readback(self):   # r2 A1, r3 15359056 A1/A20
        # the download is counted at its own site, per frame; the presentation's route stays what it was
        self.assert_costs("validation-readback")
        s = gpm.load_session(GOLDEN / "validation-readback" / "noreadback-s2.jsonl")
        routes = [e["route"] for e in s["events"] if e["kind"] == "present"]
        self.assertEqual(routes, ["texture_no_readback"] * 3)
        self.assertEqual(s["events"][-1]["processing_readbacks"], 1)

    def test_a_failed_capture_paint_never_discharges_its_presentation(self):   # r2 A2
        self.assert_costs("offscreen-capture-failed")
        s = gpm.load_session(GOLDEN / "offscreen-capture-failed" / "main-s2.jsonl")
        p = next(e for e in s["events"] if e["kind"] == "present" and e["frame"] == 11)
        self.assertEqual((p["painted_serial"], p["digest"]["basis"]), (p["serial"] + 1, "unavailable"))

    def test_a_committed_capture_paint_counts_like_any_paint(self):   # r2 A2, the good path
        s = next(x for x in good_sessions() if x["name"] == "main-s2.jsonl")
        warm, cur = [], None
        for e in s["events"]:
            cur = e["phase"] if e["kind"] == "phase" else cur
            if e["kind"] == "present" and cur == "warm":
                warm.append(e)
        self.assertEqual([(p["frame"], p["painted_serial"] == p["serial"]) for p in warm], [(10, True), (11, True), (12, True)])

    def test_unresolved_recon_dll_is_unbound(self):   # r2 A3
        self.assert_costs("dll-unresolved")
        s = gpm.load_session(GOLDEN / "dll-unresolved" / "main-s2.jsonl")
        self.assertEqual(s["head"]["dll_sha256"], "")

    def test_a1_a_paint_before_the_window_never_proves_a_row(self):   # r2 continuation, 88dd8c7e A1 opening edge
        self.assert_costs("paint-before-window")
        s = gpm.load_session(GOLDEN / "paint-before-window" / "main-s2.jsonl")
        first = next(e for e in s["events"] if e["kind"] == "present")
        self.assertEqual((first["frame"], first["painted_serial"] == first["serial"]), (10, True))
        self.assertEqual(first["digest"], {"basis": "unavailable", "failure": "painted_before_window"})

    def test_a1_a_capture_paint_after_the_window_is_refused_not_uncounted(self):   # 88dd8c7e A1 closing edge
        self.assert_costs("paint-after-window")
        s = gpm.load_session(GOLDEN / "paint-after-window" / "main-s2.jsonl")
        last = [e for e in s["events"] if e["kind"] == "present"][-1]
        self.assertEqual((last["frame"], last["painted_serial"] == last["serial"]), (10, True))
        self.assertEqual(last["digest"], {"basis": "unavailable", "failure": "painted_after_window"})
        # the capture's readback happened with intake closed: not counted, so its paint cannot prove the row either
        self.assertEqual(s["events"][-1]["capture_readbacks"], 1)

    def test_the_self_check_runs_once_in_cold_and_never_in_no_readback(self):
        for s in good_sessions():
            phases = [e for e in s["events"] if e["kind"] in ("phase", "end")]
            if s["name"].startswith("main"):
                # the one self-check readback lands inside cold and is the only capture of the session
                self.assertEqual([p["capture_readbacks"] for p in phases], [0, 1, 1, 1, 1, 1], s["name"])
            else:
                self.assertEqual([p["capture_readbacks"] for p in phases], [0, 0], s["name"])


class CommandLineTests(unittest.TestCase):
    def setup_request(self, tmp: Path, evidence: Path | None = None):
        req = tmp / "request"
        req.mkdir()
        (req / "request.json").write_text(json.dumps({"source": base.SOURCE, "host": "bachelor", "attempt": 1,
                                                      "cases": ["preview"]}))
        (req / "binding.json").write_text(json.dumps(dict(BINDING, archive="d" * 64)))
        (tmp / "a.bin").write_bytes(CLIP_A_BYTES)
        (tmp / "b.bin").write_bytes(CLIP_B_BYTES)
        return req, evidence or (GOLDEN / "good")

    def argv(self, tmp, req, ev, out, a_id="M16-1243", b_id="M16-1456"):
        return ["--request", str(req), "--evidence", str(ev), "--clip", f"A={a_id}={tmp / 'a.bin'}",
                "--clip", f"B={b_id}={tmp / 'b.bin'}", "--out", str(out), "--repo", str(ROOT)]

    def test_end_to_end_from_writer_output(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            out = tmp / "out" / "preview-matrix.json"
            self.assertEqual(gpm.main(self.argv(tmp, req, ev, out), FOOTAGE_TABLE), 0)
            doc = json.loads(out.read_text())
            self.assertEqual((doc["status"], doc["running"], len(doc["preview"])), ("measured", False, 24))
            base.check_preview(doc["preview"], base.pin_from(doc["preview"]))

    def test_consent_errors_refuse_before_any_row(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            self.assertEqual(gpm.main(self.argv(tmp, req, ev, tmp / "o.json", b_id="M16-1457"), FOOTAGE_TABLE), 1)
            self.assertFalse((tmp / "o.json").exists())
            self.assertEqual(gpm.main(self.argv(tmp, req, ev, tmp / "o.json", a_id="M16-1456", b_id="M16-1243"),
                                      FOOTAGE_TABLE), 1)
            self.assertFalse((tmp / "o.json").exists())
            (tmp / "a.bin").write_bytes(CLIP_A_BYTES + b"x")   # not the consented bytes any more
            self.assertEqual(gpm.main(self.argv(tmp, req, ev, tmp / "o.json"), FOOTAGE_TABLE), 1)
            self.assertFalse((tmp / "o.json").exists())

    def test_one_failure_scenario_makes_the_matrix_partial(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            ev = tmp / "evidence"
            ev.mkdir()
            for p in (GOLDEN / "good").glob("*.jsonl"):
                (ev / p.name).write_bytes(p.read_bytes())
            (ev / "main-s2.jsonl").write_bytes((GOLDEN / "stale-paint" / "main-s2.jsonl").read_bytes())
            req, _ = self.setup_request(tmp, ev)
            out = tmp / "m.json"
            self.assertEqual(gpm.main(self.argv(tmp, req, ev, out), FOOTAGE_TABLE), 1)
            doc = json.loads(out.read_text())
            self.assertEqual(doc["status"], "partial")
            self.assertEqual(len(doc["preview"]), 19)


def _function_body(text: str, signature: str) -> str:
    """The brace-balanced body of the first function whose definition starts with ``signature``."""
    start = text.index(signature)
    i = text.index("{", start)
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[i:j + 1]
    raise AssertionError(f"unbalanced body for {signature}")


def _strip_comments(text: str) -> str:
    """``text`` with /* */ and // comments blanked (a comment naming wait_until is not a wait)."""
    text = re.sub(r"/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m.group(0)), text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def _answer_wait_reasons(main: str, deadline: str) -> list[str]:
    """r13 (r12 OPEN, class PLAYBACK-BACKEND-PROBE-WAIT-WALL-CLOCK-1): the session end waited for the backend-info answer
    with std::future::wait_until on its steady deadline, which MinGW libstdc++ (no futex, no pthread_cond_clockwait) runs
    on the wall clock, so a clock set back 60 s held the GUI thread 60 s past the 500 ms bound. The only wait is now
    preview_evidence::waitBackendInfoAnswer (the steady poll, then the read's own stamp for an answer seen late), the
    worker writes its answer and stamp and then publishes through a release store of an atomic flag, and only an answer
    whose read was stamped by the deadline is ready (r13 pass 1 A2: never an after-publication stamp, which refused a
    timely read whose worker was descheduled before stamping). Returns what is missing; [] when it holds."""
    reasons = []
    finish = _strip_comments(_function_body(main, "bool MainWindow::finishPreviewEvidenceSession("))
    flat = " ".join(finish.split())
    for wall in (r"\.\s*wait_until\s*\(", r"\.\s*wait_for\s*\(", r"\bstd::future\b", r"\bstd::promise\b",
                 r"\bget_future\s*\(", r"\bset_value\s*\(", r"\bcondition_variable\b", r"\bsystem_clock\b"):
        if re.search(wall, finish):
            reasons.append(f"the session end has {wall}")
    calls = len(re.findall(r"\bpreview_evidence::waitBackendInfoAnswer\s*\(", finish))
    if calls != 1:
        reasons.append(f"{calls} waitBackendInfoAnswer calls in the session end")
    if ("[&answer]() { return answer->finished.load( std::memory_order_acquire ); }, [&answer]() { return "
            "std::chrono::steady_clock::time_point( std::chrono::duration_cast< std::chrono::steady_clock::duration>( "
            "std::chrono::nanoseconds( answer->answeredAtNs ) ) ); }, backendInfoDeadline )") not in flat:
        reasons.append("the wait does not peek the acquire-loaded finished flag, with the read's stamp, on the deadline")
    if "std::atomic<bool> finished{ false };" not in flat:
        reasons.append("no std::atomic<bool> finished{ false };")
    if re.search(r"\bPublishStamp\b|stampAfterPublishing", finish):
        reasons.append("an after-publication stamp (r13 pass 1 A2)")
    read = flat.find("answer->read = previewEvidenceReadBackendInfoInTime(")
    answered = flat.find("answer->answeredAtNs = ")
    store = flat.find("answer->finished.store( true, std::memory_order_release );")
    if store < 0:
        reasons.append("no release store of finished")
    elif not 0 <= read < answered < store:
        reasons.append("the answer and its stamp are not written before the release store")
    if "const bool backendInfoReady = backendInfoWait == preview_evidence::BackendInfoWait::AnsweredInTime;" not in flat:
        reasons.append("ready is not exactly an answer stamped by the deadline")
    if "if( backendInfoStarted && !backendInfoAnswered ) llrpGpuPlaybackReconSetWedged( 1 );" not in flat:
        reasons.append("the wedge does not latch exactly an unanswered read")
    try:
        helper = _strip_comments(_function_body(deadline, "BackendInfoWait waitBackendInfoAnswer("))
    except ValueError:
        return reasons + ["no waitBackendInfoAnswer in PreviewEvidenceDeadline.h"]
    hflat = " ".join(helper.split())
    for wall in ("wait_until", "wait_for", "system_clock", "condition_variable", "future", "sleep_for"):
        if wall in hflat:
            reasons.append(f"the helper has {wall}")
    if hflat.count("steady_poll::waitSteadyPolled(") != 1:
        reasons.append("the helper does not make exactly one steady poll")
    poll = hflat.find("if( steady_poll::waitSteadyPolled( finished, deadline, steady_poll::kSliceMs, now, sleep ) ) "
                      "return BackendInfoWait::AnsweredInTime;")
    seen = hflat.find("if( !finished() ) return BackendInfoWait::NoAnswer;")
    stamped = hflat.find("return answeredAt() <= deadline ? BackendInfoWait::AnsweredInTime : "
                         "BackendInfoWait::AnsweredLate;")
    if not 0 <= poll < seen < stamped:
        reasons.append("the helper is not: the poll, then visibility, then the read's own stamp against the deadline")
    if re.search(r"\bPublishStamp\b|publishedBy", helper):
        reasons.append("the helper reads an after-publication stamp (r13 pass 1 A2)")
    return reasons


class AppWiringContractTests(unittest.TestCase):
    """r2 (adversary 58c1e858): the app-side wiring the fixture cannot run (no playback here). Each test pins the
    source shape that closes one finding; the fixture scenarios above prove the writer's side of the same rule."""

    MAIN = (ROOT / "platform" / "qt" / "MainWindow.cpp").read_text(encoding="utf-8")
    WINDOW = (ROOT / "platform" / "qt" / "GpuDisplayWindow.cpp").read_text(encoding="utf-8")
    DIGEST = (ROOT / "platform" / "qt" / "GpuPresentedFrameDigest.cpp").read_text(encoding="utf-8")
    DEADLINE = (ROOT / "platform" / "qt" / "PreviewEvidenceDeadline.h").read_text(encoding="utf-8")

    VIEWPORT = (ROOT / "platform" / "qt" / "GpuDisplayViewport.cpp").read_text(encoding="utf-8")

    def test_a1_every_frame_download_is_counted_where_it_happens(self):
        # r3 (15359056 A1/A20): each glGetTexImage of a presentation texture in the GL window and the viewport, the
        # reuse-miss dump's two Bayer downloads and the validation's recon replay count one processing readback
        for name, text in (("GpuDisplayWindow.cpp", self.WINDOW), ("GpuDisplayViewport.cpp", self.VIEWPORT)):
            for m in re.finditer(r"glGetTexImageProc\(GL_TEXTURE_2D", text):
                before = text[max(0, m.start() - 400):m.start()]
                self.assertIn("preview_evidence::global().noteProcessingReadback()", before, f"{name}@{m.start()}")
        dump = _function_body(self.WINDOW, "void GpuDisplayWindow::dumpWarmOutputReuseMiss(")
        self.assertEqual(dump.count("noteProcessingReadback()"), 2)
        replay = self.MAIN.index("llrpGpuPlaybackReconRunCpu16Probe(\n                        &gpuReconState,")
        self.assertIn("noteProcessingReadback()", self.MAIN[replay - 500:replay])
        note = _function_body(self.MAIN, "void MainWindow::notePreviewEvidencePresentation(")
        self.assertNotIn("playbackGpuNoReadbackOutputValidationEnabled", note)   # never a session-wide inference
        session = _function_body(self.MAIN, "bool MainWindow::openPreviewEvidenceSession(")
        self.assertIn("OUTPUT_VALIDATION_READS_BACK", session)

    def test_counters_are_scoped_to_the_open_phase(self):
        header = (ROOT / "platform" / "qt" / "PreviewPresentationEvidence.h").read_text(encoding="utf-8")
        self.assertIn("void noteProcessingReadback() { if ( intakeOpen() ) ++m_processingReadbacks; }", header)
        self.assertIn("void noteCaptureReadback() { if ( intakeOpen() ) ++m_captureReadbacks; }", header)

    def test_a17_requested_scale_is_taken_when_the_phase_starts(self):
        smoke = _function_body(self.MAIN, "int MainWindow::runGuiPlaybackSmoke(")
        scale = smoke.index("setRequestedScale( playbackScaleFactorPolicyDecision() )")
        self.assertLess(smoke.index("openMlvSet( QStringList() << inputInfo.absoluteFilePath() );"), scale)
        self.assertLess(scale, smoke.index("preview_evidence::global().phase( options.previewEvidencePhase );"))

    def test_a4_an_evidence_run_holds_its_clip_from_the_open(self):
        smoke = _function_body(self.MAIN, "int MainWindow::runGuiPlaybackSmoke(")
        # r2 continuation: the visual-capture line stays byte-for-byte what tests/console/test_visual_capture_source_difference
        # .cpp pins; the evidence run sets the hold on its own line
        self.assertIn("m_holdClipSourceFromOpen = !options.visualCaptureDir.isEmpty();\n", smoke)
        self.assertIn("if( !options.previewEvidencePath.isEmpty() ) m_holdClipSourceFromOpen = true;", smoke)

    def test_a2_only_a_composed_paint_discharges_a_presentation(self):
        paint = _function_body(self.WINDOW, "void GpuDisplayWindow::paintGL(")
        self.assertIn("if ( playback_paint_credit::paintIsComposed() ) evidence.notePaint(paint);", paint)
        self.assertIn("else evidence.holdOffscreenPaint(paint);", paint)
        grab = _function_body(self.WINDOW, "bool GpuDisplayWindow::grabPresentedFramebufferIfActive(")
        fail = grab.index("if ( !win->m_captureReadbackSucceeded )")
        swap = grab.index("swapOutsidePaintEventAndRecord(win, glContext);")
        self.assertIn("dropOffscreenPaint()", grab[fail:swap])
        self.assertIn("commitOffscreenPaint(", grab[swap:])

    def test_a3_dll_identity_is_the_loaded_module(self):
        evidence_code = (_function_body(self.MAIN, "bool MainWindow::openPreviewEvidenceSession(")
                         + _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession("))
        self.assertNotIn("MLVAPP_GPU_PLAYBACK_RECON_DLL", evidence_code)
        finish = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        self.assertIn("backendInfo.resolved_path", finish)
        self.assertLess(finish.index("setDllSha256"), finish.index("writer.end()"))
        # r3 (15359056 A6): a relative fallback name or a module this process has not loaded is never hashed
        self.assertIn("!QFileInfo( loadedDll ).isAbsolute()", finish)
        self.assertIn("GetModuleHandleW(", finish)

    def test_a5_token_is_the_opened_clips_mlvi_and_must_match_the_path(self):
        smoke = _function_body(self.MAIN, "int MainWindow::runGuiPlaybackSmoke(")
        opened = smoke.index("openMlvSet( QStringList() << inputInfo.absoluteFilePath() );")
        check = smoke.index("clipTokenForMlviBlock(")
        self.assertLess(opened, check)
        self.assertIn("&m_pMlvObject->MLVI", smoke[check:check + 300])
        self.assertIn("CLIP_CHANGED_DURING_OPEN", smoke[check:check + 800])
        self.assertLess(check, smoke.index("preview_evidence::global().clipOpen( loadedToken"))

    def test_a18_a_failed_unmap_is_no_digest(self):
        body = _function_body(self.DIGEST, "bool GpuPresentedFrameDigest::digestTarget(")
        self.assertIn("unmapped = gl->glUnmapBuffer(GL_SHADER_STORAGE_BUFFER) == GL_TRUE;", body)
        self.assertIn("if ( !unmapped ) hex.clear();", body)

    def test_a20_a18_the_session_ends_only_on_the_success_exit_and_never_waits(self):
        smoke = _function_body(self.MAIN, "int MainWindow::runGuiPlaybackSmoke(")
        self.assertEqual(smoke.count("finishPreviewEvidenceSession()"), 1)
        finish = smoke.index("finishPreviewEvidenceSession()")
        done = smoke.index('out << "[GUI-SMOKE] DONE clip="')
        # r3 (15359056 A18): after the last verdict; r2 continuation (88dd8c7e A19): BEFORE the DONE line, so a run whose
        # evidence was not published never prints DONE, and nothing returns success between them
        self.assertLess(finish, done)
        self.assertNotIn("return 0;", smoke[finish:done])
        self.assertEqual(smoke[done:].count("return 0;"), 1)
        for verdict in ("return 14;", "return 10;", "return 9;", "return 8;"):
            self.assertNotIn(verdict, smoke[finish:], verdict)   # every failing verdict is decided before the end
        # r5: intake stops right after the playedMs sample (the pace guard pins the loop exit through that sample);
        # test_r5_intake_stops_right_after_the_measured_interval_is_sampled pins that nothing runs between them
        self.assertLess(smoke.index("const qint64 playedMs = playbackClock.elapsed();"),
                        smoke.index("preview_evidence::global().stopIntake();"))
        self.assertLess(smoke.index("preview_evidence::global().stopIntake();"), finish)
        # r3 (15359056 A2): the end dispatches no events and waits for nothing (it times one bounded call, below)
        body = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        self.assertNotIn("processEvents", body)
        self.assertIsNone(re.search(r"\bwhile\s*\(|\bfor\s*\(|Sleep\(|msleep\(", body))

    def test_a1_the_phase_opens_only_once_the_measured_clock_runs(self):   # r2 continuation, 88dd8c7e A1
        smoke = _function_body(self.MAIN, "int MainWindow::runGuiPlaybackSmoke(")
        phase = smoke.index("preview_evidence::global().phase( options.previewEvidencePhase );")
        self.assertEqual(smoke.count("preview_evidence::global().phase("), 1)
        play = smoke.index('programmaticPlay( "gui-smoke-measured"')
        clock = smoke.index("playbackClock.restart();", play)
        self.assertLess(play, clock)
        self.assertLess(clock, phase)
        self.assertNotIn("processEvents", smoke[clock:phase])
        header = (ROOT / "platform" / "qt" / "PreviewPresentationEvidence.h").read_text(encoding="utf-8")
        self.assertIn("markIfOutsideWindow(&m_heldPaint);", header)   # a held capture paint is marked when taken
        writer = (ROOT / "platform" / "qt" / "PreviewPresentationEvidence.cpp").read_text(encoding="utf-8")
        note = _function_body(writer, "void Writer::notePaint(")
        self.assertLess(note.index("markIfOutsideWindow(&paint);"), note.index("m_join.notePaint("))

    def test_a2_the_evidence_run_checks_the_open_guard_held_and_unchanged(self):   # r2 continuation, 88dd8c7e A2
        guard = _function_body(self.MAIN, "QString MainWindow::previewEvidenceSourceGuardRefusal(")
        for needle in ("SourceWriteGuard::excludesExistingWriters()", "m_clipOpenSourceGuard->held()",
                       "m_clipOpenSourceGuard->unchanged()", "m_clipOpenSourceStampObject != static_cast<const void *>( m_pMlvObject )",
                       "m_clipLifecycleBarrier.generation()"):
            self.assertIn(needle, guard)
        smoke = _function_body(self.MAIN, "int MainWindow::runGuiPlaybackSmoke(")
        check = smoke.index("previewEvidenceSourceGuardRefusal()")
        self.assertLess(smoke.index("openMlvSet( QStringList() << inputInfo.absoluteFilePath() );"), check)
        self.assertLess(check, smoke.index("preview_evidence::global().clipOpen( loadedToken"))
        self.assertIn("return 2;", smoke[check:check + 300])
        finish = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        at = finish.index("previewEvidenceSourceGuardRefusal()")
        self.assertIn("writer.abandon(", finish[at:at + 300])
        self.assertLess(at, finish.index("writer.end()"))

    def test_a18_a_failed_screen_draw_is_never_a_digest(self):   # r2 continuation, 88dd8c7e A18
        paint = _function_body(self.WINDOW, "void GpuDisplayWindow::paintGL(")
        drain = paint.index("for ( int i = 0; i < 8 && glGetError() != GL_NO_ERROR; ++i ) {}")
        self.assertLess(drain, paint.index("glClear(GL_COLOR_BUFFER_BIT);"))   # before the screen's own clear
        screen = paint.index("glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);")
        read = paint.index("const GLenum evidenceScreenDrawError = evidenceDigest ? glGetError() : GL_NO_ERROR;")
        target = paint.index("m_presentedDigest.drawToTarget(")
        self.assertLess(screen, read)
        self.assertLess(read, target)
        self.assertIn("gpu_digest_screen_draw_gl_error_0x", paint[read:target])
        self.assertIn("else if ( evidenceDigest )", paint[read:target])   # the copy is drawn only after a clean screen draw

    def test_a19_the_backend_info_call_is_bounded_or_a_typed_overrun(self):   # 88dd8c7e A19, b9f92abc A17
        finish = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        # the call (whose drain after the acquire can block for good) runs on its own detached thread; this thread waits
        # for its answer at most the bound, in fact
        # r8 (adversary fc79fa4d pass-2 A15): the worker's read runs on the session's own start and bound
        worker = finish.index("std::thread( [answer, backendInfoStartedAtNs, backendInfoMutexWaitNs, backendInfoBoundNs]() {")
        call = finish.index("answer->read = previewEvidenceReadBackendInfoInTime( &answer->info, &answer->answeredAtNs, "
                            "answer->gate,")
        # r13: a heap handle passed to detachOrKeep (a temporary's throwing detach was std::terminate)
        detach = finish.index("(void)detachOrKeep( worker );")
        # r6 (A17): the wait is on an absolute deadline; r13: through the steady poll only (test_r13_*)
        wait = finish.index("preview_evidence::waitBackendInfoAnswer(")
        self.assertLess(worker, call)
        self.assertLess(call, detach)
        self.assertLess(detach, wait)
        self.assertNotIn("llrpGpuPlaybackReconGetBackendInfoWithin( &backendInfo", finish)   # never on this thread
        # r11: the gate's revoke now sits between the wait and the overrun (test_r11_a15_the_claim_is_between_...)
        # r13: the wait call and its two flags take more text than the future's one line did
        self.assertIn("PREVIEW_EVIDENCE_BACKEND_INFO_OVERRUN", finish[wait:wait + 2600])
        self.assertIn("writer.abandon(", finish[wait:wait + 2600])
        self.assertLess(wait, finish.index("backendInfo = answer->info;"))
        self.assertLess(wait, finish.index("writer.end()"))
        self.assertIn("const int backendInfoMutexWaitMs = 400;", finish)
        self.assertIn("const int backendInfoBoundMs = 500;", finish)
        writer = (ROOT / "platform" / "qt" / "PreviewPresentationEvidence.cpp").read_text(encoding="utf-8")
        end = _function_body(writer, "bool Writer::end(")
        self.assertIn("QSaveFile save(path);", end)
        self.assertIn("save.cancelWriting();", end)
        self.assertNotIn("m_file.write(", end)   # the reservation itself is never written to

    def test_b_a16_a_present_reports_the_original_frame_number(self):   # r2 continuation, b9f92abc A16
        note = _function_body(self.MAIN, "void MainWindow::notePreviewEvidencePresentation(")
        self.assertNotIn("p.frame = static_cast<qint64>( displayFrame );", note)   # never the timeline index
        self.assertIn("p.frame = static_cast<qint64>( getMlvFrameNumber( m_pMlvObject, displayFrame ) );", note)
        lookup = note.index("getMlvFrameNumber(")
        guard = note.index("p.clipToken == writer.currentClip()")
        self.assertLess(note.index("p.frame = -1;"), guard)
        self.assertLess(guard, lookup)
        self.assertIn("displayFrame < static_cast<uint64_t>( getMlvFrames( m_pMlvObject ) )", note[guard:lookup])

    def test_b_a18_the_open_guard_stands_only_over_files_held_from_before_the_open(self):   # b9f92abc A18
        smoke = _function_body(self.MAIN, "int MainWindow::runGuiPlaybackSmoke(")
        take = smoke.index("m_clipPreOpenGuard = std::make_shared<visual_capture_source_difference::PreOpenWriteGuard>( "
                           "inputInfo.absoluteFilePath() );")
        opened = smoke.index("openMlvSet( QStringList() << inputInfo.absoluteFilePath() );")
        self.assertLess(smoke.index("m_holdClipSourceFromOpen = !options.visualCaptureDir.isEmpty();"), take)
        self.assertIn("if( m_holdClipSourceFromOpen )", smoke[take - 120:take])
        self.assertLess(take, opened)
        self.assertIn("m_clipPreOpenGuard.reset();", smoke[opened:opened + 200])
        stamp = _function_body(self.MAIN, "void MainWindow::recordClipOpenSourceStamp(")
        made = stamp.index("m_clipOpenSourceGuard = std::make_shared<visual_capture_source_difference::SourceWriteGuard>(")
        check = stamp.index("m_clipPreOpenGuard->covers( m_pMlvObject->file, m_pMlvObject->filenum )")
        self.assertLess(made, check)
        self.assertIn("m_clipOpenSourceGuard.reset();", stamp[check:check + 200])
        self.assertNotIn("m_clipPreOpenGuard.reset();", stamp[check:])   # r6 (A1): held across the whole set
        guard = (ROOT / "platform" / "qt" / "SourcePreOpenGuard.h").read_text(encoding="utf-8")
        self.assertIn("GENERIC_READ, FILE_SHARE_READ,", guard)   # writers are excluded while it is held
        # the loader's own chunk naming (src/mlv/video_mlv.c): the last two characters replaced by 00, 01, ...
        self.assertIn("path.left( path.size() - 2 ) + QStringLiteral( \"%1\" ).arg( seq, 2, 10, QLatin1Char( '0' ) )", guard)
        loader = (ROOT / "src" / "mlv" / "video_mlv.c").read_text(encoding="utf-8", errors="replace")
        self.assertIn('sprintf(seq_name, "%02d", seq_number);', loader)
        self.assertIn("strcpy(&filename[strlen(filename) - 2], seq_name);", loader)

    def test_b_a19_the_evidence_file_shares_no_destination_with_the_run(self):   # b9f92abc A19
        session = _function_body(self.MAIN, "bool MainWindow::openPreviewEvidenceSession(")
        shared = session.index("OUTPUT_PATH_SHARED")
        self.assertLess(shared, session.index("preview_evidence::global().open( options.previewEvidencePath"))
        for field in ("options.screenshotOutputPath", "options.windowScreenshotOutputPath", "options.inputPath",
                      "options.receiptPath", "options.stressSwitchInputPath", "options.contactSheetDir",
                      "options.contactSheetSeekDir", "options.visualCaptureDir"):
            self.assertIn(field, session[:session.index("preview_evidence::global().open(")], field)
        header = (ROOT / "platform" / "qt" / "MainWindow.h").read_text(encoding="utf-8")
        struct = header[header.index("struct GuiPlaybackSmokeOptions"):]
        struct = struct[:struct.index("};")]
        # every path option of the smoke is named in the check (a new output option must be added there too)
        names = set(re.findall(r"QString\s+(\w+(?:Path|Dir))\s*;", struct)) - {"previewEvidencePath"}
        for name in names:
            self.assertIn(f"options.{name}", session, name)

    def test_b_a22_the_digest_is_taken_at_the_clips_display_size_on_every_route(self):   # b9f92abc A22
        paint = _function_body(self.WINDOW, "void GpuDisplayWindow::paintGL(")
        self.assertIn("m_presentedDigest.drawToTarget(\n            context(), evidenceWidth, evidenceHeight,", paint)
        self.assertIn("paint.width = evidenceWidth;", paint)
        self.assertIn("paint.height = evidenceHeight;", paint)
        self.assertIn("preview_evidence::global().clipDisplayWidth()", paint)
        self.assertIn("gpu_digest_clip_display_size_unknown", paint)
        smoke = _function_body(self.MAIN, "int MainWindow::runGuiPlaybackSmoke(")
        size = smoke.index("preview_evidence::global().setClipDisplaySize(")
        self.assertIn("mainWindowGpuTexturePresentDisplaySize(", smoke[size - 400:size])
        self.assertLess(size, smoke.index("preview_evidence::global().phase( options.previewEvidencePhase );"))

    def test_c_a1_allocating_the_target_keeps_the_screen_draws_texture_bound(self):   # r2 continuation, e5edc7ad A1
        body = _function_body(self.DIGEST, "bool GpuPresentedFrameDigest::drawToTarget(")
        alloc = body.index("m_target = new QOpenGLFramebufferObject(")
        self.assertLess(body.index("gl->glGetIntegerv(GL_ACTIVE_TEXTURE, &activeUnit);"), alloc)
        self.assertLess(body.index("gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &boundTexture);"), alloc)
        restore = body.index("gl->glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(boundTexture));")
        self.assertLess(alloc, body.index("gl->glActiveTexture(static_cast<GLenum>(activeUnit));"))
        self.assertLess(alloc, restore)
        self.assertLess(restore, body.index("draw();"))

    def test_c_a8_an_unanswered_read_latches_the_wedge_before_teardown(self):   # e5edc7ad A8
        finish = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        wait = finish.index("preview_evidence::waitBackendInfoAnswer(")
        # r13: an answer published after the bound has let the mutex go; only an unanswered read latches the wedge
        wedge = finish.index("if( backendInfoStarted && !backendInfoAnswered ) llrpGpuPlaybackReconSetWedged( 1 );")
        self.assertLess(wait, wedge)
        self.assertLess(wedge, finish.index("writer.abandon( backendInfoStarted"))

    def test_c_a7_destinations_are_compared_where_they_resolve_and_the_runner_refuses_its_own(self):   # e5edc7ad A7
        session = _function_body(self.MAIN, "bool MainWindow::openPreviewEvidenceSession(")
        # r18 pass 1 (bbb82791 A2): resolved through the longest existing prefix (PreviewEvidenceDestination.h)
        self.assertIn("QFileInfo( QString::fromStdString( path ) ).canonicalFilePath().toStdString();", session)
        self.assertIn("preview_evidence::destinationResolvedPath( absoluteOf( path ), canonicalOf )", session)
        self.assertIn('qEnvironmentVariable( "MLVAPP_STAGE_TIMING_FILE" )', session)
        runner = (ROOT / "tools" / "profiling" / "run-release-gui-smoke.ps1").read_text(encoding="utf-8")
        check = runner.index("PREVIEW_EVIDENCE_OUTPUT_PATH_SHARED")
        self.assertLess(runner.index("$runnerOwnedOutputs = @($outputPath)"), check)
        self.assertIn("$runnerOwnedOutputs += $stageLogPath", runner)
        self.assertLess(check, runner.index("$arguments += $AdditionalArgs"))

    def test_c_a22_session_end_counts_are_taken_after_end(self):   # e5edc7ad A22 (advisory, in scope)
        finish = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        end = finish.index("const bool ok = writer.end();")
        self.assertLess(end, finish.index("const int presents = writer.presentsWritten();"))
        self.assertLess(end, finish.index("const int unpainted = writer.unpaintedWritten();"))

    # r5 (hosted CI on 6b754082): two literal pins owned by other cards went red, because this card's code sat inside
    # the text they pin. These are the same pins, restated here so the card's own fast suite catches the class.
    PACE_GUARD_LOOP_EXIT = ("        waitGuiThreadForSmokeEvents( 10 );\n"
                            "    }\n"
                            "    m_pacedMeasuredHoldSession = 0;\n"
                            "    endMeasuredDispatchLoop();\n"
                            "    const qint64 playedMs = playbackClock.elapsed();\n")

    def test_r5_the_app_never_spells_the_loop_option(self):
        # test_playback_clip_length_gate.py RuntimeBackstopBehaviourTests::test_the_app_refuses_loop_and_has_a_launch_only_mode:
        # MainWindow.cpp never reads options.loopPlayback (main.cpp refuses --loop before the options exist)
        self.assertEqual(self.MAIN.count("options.loopPlayback"), 0, "MainWindow.cpp spells options.loopPlayback")
        main_cpp = (ROOT / "platform" / "qt" / "main.cpp").read_text(encoding="utf-8")
        self.assertIn("--loop is refused", main_cpp)
        self.assertIn("options.loopPlayback = false;", main_cpp)

    def test_r5_the_measured_loop_exit_is_the_pace_guards_literal_span(self):
        # tests/console/test_playback_native_pace_guard.cpp PlaybackUnpacedWiring.APacedPlayHoldsAtItsRequiredFramesOnly...:
        # nothing sits between the loop's end, endMeasuredDispatchLoop() and the playedMs sample
        smoke = _function_body(self.MAIN, "int MainWindow::runGuiPlaybackSmoke(")
        self.assertEqual(smoke.count(self.PACE_GUARD_LOOP_EXIT), 1)

    def test_r5_intake_stops_right_after_the_measured_interval_is_sampled(self):
        # A20 (58c1e858) still holds: the phase takes no presentation after the measured window, and nothing between
        # the playedMs sample and stopIntake() dispatches events or waits (only comment lines may sit there)
        smoke = _function_body(self.MAIN, "int MainWindow::runGuiPlaybackSmoke(")
        stop = "    if( preview_evidence::enabled() ) preview_evidence::global().stopIntake();\n"
        self.assertEqual(smoke.count("stopIntake()"), 1)
        after = smoke.index(self.PACE_GUARD_LOOP_EXIT) + len(self.PACE_GUARD_LOOP_EXIT)
        at = smoke.find(stop, after)
        self.assertGreaterEqual(at, after, "stopIntake() is not after the playedMs sample")
        between = [ln.strip() for ln in smoke[after:at].splitlines() if ln.strip()]
        self.assertTrue(all(ln.startswith("//") for ln in between), between)

    def test_r6_the_seek_dir_identity_refusal_stays_the_last_refusal_before_the_run(self):
        # r6 (hosted CI on 661a1f758): tests/console/test_contact_sheet_capture_wiring.cpp
        # ContactSheetSeekDirIdentity.TheCliComparesTheDirsOnDiskOnlyAfterEveryOtherArgumentCheck pins exactly one
        # "return " between the on-disk seek-dir compare and the MainWindow construction. This card's
        # --preview-evidence refusals are argument checks, so they run before that compare.
        main_cpp = (ROOT / "platform" / "qt" / "main.cpp").read_text(encoding="utf-8")
        prepare = main_cpp.index(
            "output_dir_identity::prepareSeparateDirectories(options.contactSheetSeekDir, options.contactSheetDir)")
        window = main_cpp.index("MainWindow window(smokeArgc, smokeArgv);")
        self.assertLess(prepare, window)
        span = main_cpp[prepare:window]
        self.assertEqual(span.count("return "), 1, "a refusal sits after the on-disk seek-dir compare")
        self.assertNotIn("previewEvidence", span)
        frames = main_cpp.index("if (parser.isSet(contactSheetSeekFramesOpt))")
        for needle in ("--preview-evidence-phase needs --preview-evidence.",
                       "--preview-evidence needs a file path.",
                       "options.previewEvidencePath = "):
            self.assertLess(main_cpp.index(needle), prepare, needle)
            self.assertNotEqual(main_cpp.index(needle), -1)
        self.assertLess(frames, prepare)

    # r7 pass 2 (adversary fc79fa4d A7): the phase VALUE is an argument check too (COLD, or any other spelling, used to
    # reach the on-disk seek-dir compare and be refused only by MainWindow), so it is refused before that compare.
    def test_r7_p2_a7_an_unsupported_phase_value_is_refused_before_the_on_disk_compare(self):
        main_cpp = (ROOT / "platform" / "qt" / "main.cpp").read_text(encoding="utf-8")
        prepare = main_cpp.index(
            "output_dir_identity::prepareSeparateDirectories(options.contactSheetSeekDir, options.contactSheetDir)")
        check = main_cpp.index('if (options.previewEvidencePhase != QStringLiteral("cold")')
        self.assertLess(main_cpp.index("options.previewEvidencePhase = parser.value(previewEvidencePhaseOpt);"), check)
        self.assertLess(check, prepare)
        block = main_cpp[check:check + 400]
        self.assertIn('&& options.previewEvidencePhase != QStringLiteral("no-readback"))', block)
        self.assertIn("PHASE_UNSUPPORTED phase=", block)
        self.assertIn("return 2;", block)
        # the session keeps its own check, with the same two values
        self.assertIn('if( phase != QStringLiteral( "cold" ) && phase != QStringLiteral( "no-readback" ) )', self.MAIN)

    # r6 (adversary 8b07f68d A17): a backend-info answer stamped after the bound is dropped, whenever the GUI thread
    # looks. The verdict is a pure function; this builds the fake-clock sweep and runs it (no sleeps).
    def test_r6_a17_backend_info_deadline_sweep(self):
        import shutil
        import subprocess
        import tempfile
        compiler = shutil.which("g++") or shutil.which("c++") or shutil.which("clang++")
        if not compiler:
            self.skipTest("SKIP no C++ compiler on PATH")
        source = ROOT / "tests" / "console" / "preview_evidence_deadline_sweep.cpp"
        with tempfile.TemporaryDirectory() as tmp:
            exe = str(Path(tmp) / "preview_evidence_deadline_sweep.exe")
            build = subprocess.run([compiler, "-std=c++17", "-O0", "-o", exe, str(source)],
                                   capture_output=True, text=True, timeout=300)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([exe], capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn("SWEEP_OK points=", run.stdout)

    # r7 (adversary 8b07f68d A16): the app takes every digest at the size its GUI stretch gives; the producer derives the
    # size from RAWC alone. tests/console/preview_evidence_stretch_oracle.cpp prints every (RAWC sampling, GUI stretch)
    # pair with preview_evidence::stretchRefusal's verdict, and each admitted pair must give the producer's display_dims
    # (the exact oracle) on every clip size below. --no-gate is the rule before r7 (every pair admitted).
    _A16_SIZES = ((1920, 1080), (1736, 976), (3072, 1290), (5, 3), (64, 36), (60, 24))

    def _a16_rows(self, *args: str) -> list[tuple[int, int, int, int, int, float, float, bool]]:
        import shutil
        compiler = shutil.which("g++") or shutil.which("c++") or shutil.which("clang++")
        if not compiler:
            self.skipTest("SKIP no C++ compiler on PATH")
        source = ROOT / "tests" / "console" / "preview_evidence_stretch_oracle.cpp"
        with tempfile.TemporaryDirectory() as tmp:
            exe = str(Path(tmp) / "preview_evidence_stretch_oracle.exe")
            build = subprocess.run([compiler, "-std=c++17", "-O0", "-o", exe, str(source)],
                                   capture_output=True, text=True, timeout=300)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([exe, *args], capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        rows = []
        for line in run.stdout.splitlines():
            if line.startswith("ROW "):
                sx, sy, hi, vi, skip, gx, gy, ok = line.split()[1:]
                rows.append((int(sx), int(sy), int(hi), int(vi), int(skip), float(gx), float(gy), ok == "1"))
        self.assertEqual(len(rows), 13 * 13 * 8 * 4 * 2)
        return rows

    def _a16_mismatches(self, rows) -> list[tuple]:
        bad = []
        for sx, sy, hi, vi, skip, gx, gy, ok in rows:
            if not ok:
                continue
            aspect = gpm.mlv_aspect_ratio({"binning_x": sx, "skipping_x": 0, "binning_y": sy, "skipping_y": 0})
            for w, h in self._A16_SIZES:
                # mainWindowGpuTexturePresentScaledDimension: lround, at least 1
                app = (max(1, gpm._lround(w * gx)), max(1, gpm._lround(h * gy)))
                try:
                    producer = gpm.display_dims(w, h, aspect)
                except gpm.Refusal as exc:
                    producer = exc.code
                if app != producer:
                    bad.append((sx, sy, hi, vi, skip, w, h, app, producer))
        return bad

    def test_r7_a16_every_admitted_stretch_gives_the_producers_display_size(self):
        rows = self._a16_rows()
        self.assertEqual(self._a16_mismatches(rows), [])
        verdict = {(sx, sy, hi, vi, skip): ok for sx, sy, hi, vi, skip, _, _, ok in rows}
        # the adversary's inputs: RAWC 3x1 presented as width x3 (vertical index 3), and a receipt's X 1.25 on a clip
        # with no RAWC, are both refused; the clip's own selection is admitted
        self.assertFalse(verdict[(3, 1, 0, 3, 0)])
        self.assertFalse(verdict[(0, 0, 1, 0, 0)])
        self.assertTrue(verdict[(0, 0, 0, 0, 0)])
        self.assertTrue(verdict[(3, 5, 0, 1, 0)])   # clip B of the fixture: aspect 5/3, vertical 1.6667
        # no over-refusal: every RAWC whose selection the producer reads as the app does has its own pair admitted
        for sx in range(13):
            for sy in range(13):
                aspect = gpm.mlv_aspect_ratio({"binning_x": sx, "skipping_x": 0, "binning_y": sy, "skipping_y": 0})
                try:
                    hf, vf = gpm.stretch_for_aspect(aspect)
                except gpm.Refusal:
                    continue
                if vf < 1.0:
                    continue   # vertical 1/3: the GUI and the producer read it differently, refused on purpose
                admitted = [r for r in rows if r[0] == sx and r[1] == sy and r[7]]
                self.assertTrue(admitted, (sx, sy))
                self.assertTrue(all(abs(r[5] - hf) <= 1e-9 and abs(r[6] - vf) <= 1e-9 for r in admitted), (sx, sy))

    def test_r7_a16_the_rule_before_r7_admits_sizes_the_producer_refuses(self):
        bad = self._a16_mismatches(self._a16_rows("--no-gate"))
        self.assertTrue(bad)
        self.assertIn((3, 1, 0, 3, 0, 1920, 1080, (5760, 1080), (1920, 360)), bad)
        self.assertIn((0, 0, 1, 0, 0, 1920, 1080, (2400, 1080), (1920, 1080)), bad)

    # r7 pass 2 (adversary fc79fa4d A6): a stretch changed during the session and restored before its end passed both
    # end checks. Once the phase's display size is set, every stretch change (either combo, or a presentation whose GUI
    # stretch gives another size) is latched, and the latch alone refuses publication.
    def test_r7_p2_a6_a_stretch_changed_and_restored_during_the_session_is_refused(self):
        for combo in ("on_comboBoxHStretch_currentIndexChanged", "on_comboBoxVStretch_currentIndexChanged"):
            body = _function_body(self.MAIN, f"void MainWindow::{combo}(int index)")
            self.assertIn("if( m_previewEvidenceStretchArmed ) m_previewEvidenceStretchChanged = true;", body, combo)
        smoke = _function_body(self.MAIN, "int MainWindow::runGuiPlaybackSmoke(")
        size = smoke.index("preview_evidence::global().setClipDisplaySize(")
        reset = smoke.index("m_previewEvidenceStretchChanged = false;")
        arm = smoke.index("m_previewEvidenceStretchArmed = true;")
        self.assertLess(size, reset)
        self.assertLess(reset, arm)
        self.assertLess(arm, smoke.index("programmaticPlay( \"gui-smoke-measured\""))
        note = _function_body(self.MAIN, "void MainWindow::notePreviewEvidencePresentation(")
        at = note.index("if( m_previewEvidenceStretchArmed && m_pMlvObject )")
        self.assertIn("stretchSizeNow.width() != writer.clipDisplayWidth()", note[at:at + 600])
        self.assertIn("m_previewEvidenceStretchChanged = true;", note[at:at + 700])
        self.assertLess(at, note.index("preview_evidence::Presentation p;"))
        finish = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        self.assertIn("if( stretchRefusal || evidenceSizeMoved || m_previewEvidenceStretchChanged )", finish)
        self.assertIn("PREVIEW_EVIDENCE_STRETCH_NOT_CLIP (the stretch changed during the session)", finish)
        header = (ROOT / "platform" / "qt" / "MainWindow.h").read_text(encoding="utf-8")
        self.assertIn("bool m_previewEvidenceStretchArmed = false;", header)
        self.assertIn("bool m_previewEvidenceStretchChanged = false;", header)

    def test_r7_a16_the_publish_path_refuses_a_stretch_that_is_not_the_clips(self):
        finish = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        at = finish.index("preview_evidence::stretchRefusal(")
        self.assertIn("static_cast<double>( getMlvAspectRatio( m_pMlvObject ) ), evidenceStretchX, evidenceStretchY )",
                      finish[at:at + 200])
        self.assertIn("const double evidenceStretchX = getHorizontalStretchFactor( false );", finish)
        self.assertIn("const double evidenceStretchY = getVerticalStretchFactor( false );", finish)
        self.assertIn("evidenceSizeNow.width() != writer.clipDisplayWidth()", finish)
        self.assertIn("evidenceSizeNow.height() != writer.clipDisplayHeight()", finish)
        self.assertLess(at, finish.index("writer.end()"))
        self.assertLess(finish.index("PREVIEW_EVIDENCE_CLIP_REPLACED"), at)
        self.assertIn('#include "PreviewEvidenceStretch.h"', self.MAIN)
        for pro in (ROOT / "platform" / "qt" / "MLVApp.pro", ROOT / "tests" / "gui" / "gui_tests.pro"):
            self.assertIn("PreviewEvidenceStretch.h", pro.read_text(encoding="utf-8"), str(pro))
        # the size the session's digests were taken at is the same expression, so the moved-size check compares like
        setup = self.MAIN.index("preview_evidence::global().setClipDisplaySize( evidenceDisplaySize.width()")
        self.assertIn("getHorizontalStretchFactor( false ), getVerticalStretchFactor( false ) );",
                      self.MAIN[setup - 400:setup])

    # r7 (adversary 8b07f68d A4): a row's frame number is the index entry's frame_number, and a .MAPP sidecar can supply
    # an index whose numbers are not the VIDFs its offsets point at. tests/console/preview_evidence_index_binding_oracle.cpp
    # prints generated (entry, on-disk header) cases with preview_evidence::vidfBindingRefusal's verdict; this oracle
    # recomputes each from the bytes. --no-gate is the rule before r7 (the loaded index trusted as it is).
    @staticmethod
    def _a4_oracle(fn: int, fs: int, fo: int, bo: int, header: bytes | None) -> bool:
        # fs is the decoder's read length at fo (r7 pass 2, adversary fc79fa4d A5)
        import struct
        if header is None or header[:4] != b"VIDF":
            return False
        block_size, = struct.unpack_from("<I", header, 4)
        number, = struct.unpack_from("<I", header, 16)
        space, = struct.unpack_from("<I", header, 28)
        if number != fn or bo + 32 + space > 2 ** 64 - 1:
            return False
        return fo == bo + 32 + space and 32 + space + fs <= block_size

    def _a4_cases(self, *args: str) -> tuple[list[tuple[int, int, int, int, int, bytes | None, bool]], str]:
        import shutil
        compiler = shutil.which("g++") or shutil.which("c++") or shutil.which("clang++")
        if not compiler:
            self.skipTest("SKIP no C++ compiler on PATH")
        source = ROOT / "tests" / "console" / "preview_evidence_index_binding_oracle.cpp"
        with tempfile.TemporaryDirectory() as tmp:
            exe = str(Path(tmp) / "preview_evidence_index_binding_oracle.exe")
            build = subprocess.run([compiler, "-std=c++17", "-O0", "-o", exe, str(source)],
                                   capture_output=True, text=True, timeout=300)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([exe, *args], capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        cases = []
        for line in run.stdout.splitlines():
            if line.startswith("CASE "):
                kind, fn, fs, fo, bo, hexed, ok = line.split()[1:]
                cases.append((int(kind), int(fn), int(fs), int(fo), int(bo),
                              None if hexed == "-" else bytes.fromhex(hexed), ok == "1"))
        self.assertEqual(len(cases), 4000)
        return cases, run.stdout

    def test_r7_a4_every_index_binding_verdict_matches_the_byte_oracle(self):
        cases, out = self._a4_cases()
        disagree = [c for c in cases if c[6] != self._a4_oracle(*c[1:6])]
        self.assertEqual(disagree, [])
        self.assertTrue(all(c[6] for c in cases if c[0] == 0))
        self.assertFalse(any(c[6] for c in cases if c[0] != 0))
        self.assertIn("ADVERSARY_A4 ok=0", out)
        # r7 pass 2 (adversary fc79fa4d A5): the decoder's read, not the index size, must fit the block
        self.assertIn("ADVERSARY_A5 short_block_ok=0 whole_block_ok=1", out)

    def test_r7_a4_the_rule_before_r7_admits_an_index_number_the_vidf_does_not_hold(self):
        cases, out = self._a4_cases("--no-gate")
        disagree = [c for c in cases if c[6] != self._a4_oracle(*c[1:6])]
        self.assertTrue(disagree)
        self.assertTrue(any(c[0] == 1 for c in disagree))
        self.assertIn("ADVERSARY_A4 ok=1", out)

    def test_r7_a4_the_publish_path_binds_every_entry_to_its_vidf(self):
        # the scan: every entry with data, its header read from disk, judged by vidfBindingRefusal
        scan = _function_body(self.MAIN, "static QString previewEvidenceIndexBindingRefusal( mlvObject_t *clip )")
        at = scan.index("preview_evidence::vidfBindingRefusal(")
        loop = scan[scan.index("const uint64_t indexFrames = "):at]
        self.assertIn("for( uint64_t i = 0; i < indexFrames; ++i )", loop)
        self.assertIn("if( entry.frame_size == 0 ) continue;", loop)
        self.assertIn("getMlvVideoFrameHeaderBytes( clip, i, vidfHeader ) == 0", loop)
        self.assertIn("entry.frame_number, decodeReadBytes,", scan[at:at + 200])
        self.assertIn("entry.frame_offset, entry.block_offset,", scan[at:at + 300])
        # r7 pass 2 (adversary fc79fa4d A5): the decoder's read length (getMlvRawFrameUint16Direct): frame_size for an
        # encoded clip, the RAWI packed size for an uncompressed one
        self.assertIn("const uint64_t decodeReadBytes = encodedFrames ? static_cast<uint64_t>( entry.frame_size )", scan)
        self.assertIn("mlvRawFrameInputCapacity( clip->RAWI.xRes, clip->RAWI.yRes, clip->RAWI.raw_info.bits_per_pixel, 0,",
                      scan)
        video_c = (ROOT / "src" / "mlv" / "video_mlv.c").read_text(encoding="utf-8")
        self.assertIn("|| fread(raw_frame, packed_frame_size, 1, file) != 1)", video_c)
        self.assertIn("return QStringLiteral( \"PREVIEW_EVIDENCE_INDEX_UNBOUND index=%1", scan)
        # it runs at the measured phase's set-up, on the loaded clip, stamped with the clip's lifecycle generation
        smoke = _function_body(self.MAIN, "int MainWindow::runGuiPlaybackSmoke(")
        setup = smoke.index("m_previewEvidenceIndexRefusal = previewEvidenceIndexBindingRefusal( m_pMlvObject );")
        self.assertIn("m_previewEvidenceIndexCheckedGeneration = static_cast<quint64>( m_clipLifecycleBarrier.generation() );",
                      smoke[setup:setup + 300])
        self.assertLess(smoke.index("preview_evidence::global().setClipDisplaySize("), setup)
        self.assertLess(setup, smoke.index("programmaticPlay( \"gui-smoke-measured\""))
        # the publish path reads only the verdict (it waits for nothing: test_a20_a18) and refuses before end()
        finish = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        check = finish.index("if( !m_previewEvidenceIndexRefusal.isEmpty()")
        self.assertIn("m_previewEvidenceIndexCheckedGeneration != static_cast<quint64>( m_clipLifecycleBarrier.generation() )",
                      finish[check:check + 200])
        self.assertLess(finish.index("PREVIEW_EVIDENCE_CLIP_REPLACED"), check)
        self.assertLess(check, finish.index("writer.end()"))
        self.assertNotIn("getMlvVideoFrameHeaderBytes(", finish)
        header_text = (ROOT / "platform" / "qt" / "MainWindow.h").read_text(encoding="utf-8")
        self.assertIn('QString m_previewEvidenceIndexRefusal = QStringLiteral( "PREVIEW_EVIDENCE_INDEX_UNBOUND (the index was never checked)" );',
                      header_text)
        self.assertIn("quint64 m_previewEvidenceIndexCheckedGeneration = ~quint64( 0 );", header_text)
        self.assertIn('#include "PreviewEvidenceIndexBinding.h"', self.MAIN)
        for pro in (ROOT / "platform" / "qt" / "MLVApp.pro", ROOT / "tests" / "gui" / "gui_tests.pro"):
            self.assertIn("PreviewEvidenceIndexBinding.h", pro.read_text(encoding="utf-8"), str(pro))
        # the reader: the bytes at block_offset, under the chunk's file mutex, never written into the object
        video = (ROOT / "src" / "mlv" / "video_mlv.c").read_text(encoding="utf-8")
        body = video[video.index("int getMlvVideoFrameHeaderBytes(mlvObject_t * video, uint64_t frameIndex, uint8_t header[32])\n{"):]
        body = body[:body.index("\n}\n") + 3]
        self.assertIn("pthread_mutex_lock(video->main_file_mutex + chunk);", body)
        self.assertIn("file_set_pos(video->file[chunk], entry->block_offset, SEEK_SET) == 0", body)
        self.assertIn("fread(header, 32, 1, video->file[chunk]) == 1", body)
        self.assertLess(body.index("pthread_mutex_lock("), body.index("fread("))
        self.assertLess(body.index("fread("), body.index("pthread_mutex_unlock("))
        self.assertNotIn("video->VIDF", body)
        header = (ROOT / "src" / "mlv" / "video_mlv.h").read_text(encoding="utf-8")
        self.assertIn("int getMlvVideoFrameHeaderBytes(mlvObject_t * video, uint64_t frameIndex, uint8_t header[32]);",
                      header)

    # r8 (adversary fc79fa4d pass-2 A4): the app's digest size comes from the opened clip object, whose RAWI and RAWC a
    # .MAPP sidecar or a RAWC block after the first VIDF can supply; the producer reads the file's first blocks
    # (gpu_preview_matrix.read_clip_header). platform/qt/PreviewEvidenceClipHeader.h is the producer's rule over the same
    # bytes; tests/console/preview_evidence_clip_header_oracle.cpp runs it on generated header files, and every answer must
    # be read_clip_header's own. The generated files are named c<k>.bin: both readers take bytes and never look at a name.
    _A4P2_RAWC = ((0, 0, 0, 0), (1, 0, 1, 0), (3, 0, 5, 0), (5, 0, 4, 0), (1, 2, 1, 0), (3, 0, 1, 0), (1, 0, 3, 0),
                  (4, 0, 5, 0), (2, 3, 4, 1), (0, 0, 2, 0), (7, 0, 3, 0), (255, 255, 255, 255))
    _A4P2_DIMS = ((1920, 1080), (1736, 976), (3072, 1290), (64, 36), (60, 24), (2, 2), (1, 5), (0, 0), (65535, 3))

    @staticmethod
    def _a4p2_block(kind: bytes, size: int, body: dict[int, bytes] | None = None, length: int | None = None) -> bytes:
        import struct
        raw = bytearray(max(16, size if length is None else length))
        raw[0:4] = kind
        struct.pack_into("<I", raw, 4, size & 0xFFFFFFFF)
        for at, value in (body or {}).items():
            if at + len(value) <= len(raw):
                raw[at:at + len(value)] = value
        return bytes(raw)

    def _a4p2_case(self, rng) -> bytes:
        import struct
        mlvi_size = rng.choice((52, 52, 52, 16, 8, 1 << 21))
        data = bytearray(self._a4p2_block(b"MLVI" if rng.random() > 0.04 else b"MLVX", mlvi_size,
                                          length=52 if mlvi_size > 52 or mlvi_size < 16 else mlvi_size))
        for _ in range(rng.randint(0, 6)):
            pick = rng.random()
            size = rng.choice((180, 180, 32, 40, 16, 20, 12, 1 << 22)) if pick < 0.9 else rng.randint(0, 300)
            if pick < 0.3:
                w, h = rng.choice(self._A4P2_DIMS)
                data += self._a4p2_block(b"RAWI", size, {16: struct.pack("<HH", w, h)},
                                         length=min(size, 180) if 16 <= size else 16)
            elif pick < 0.6:
                bx, sx, by, sy = rng.choice(self._A4P2_RAWC)
                data += self._a4p2_block(b"RAWC", size, {24: bytes((bx, sx, by, sy))},
                                         length=min(size, 180) if 16 <= size else 16)
            elif pick < 0.75:
                data += self._a4p2_block(b"VIDF", size, length=min(size, 64) if 16 <= size else 16)
            else:
                data += self._a4p2_block(rng.choice((b"EXPO", b"IDNT", b"LENS", b"NULL")), size,
                                         length=min(size, 64) if 16 <= size else 16)
        if rng.random() < 0.15 and len(data) > 1:
            data = data[:rng.randint(0, len(data) - 1)]   # a short read: the file ends inside a block
        return bytes(data)

    def _a4p2_files(self, tmp: Path) -> list[tuple[Path, bytes]]:
        import random
        rng = random.Random(20261217)
        files = []
        for k in range(520):
            data = self._a4p2_case(rng)
            files.append((tmp / f"c{k}.bin", data))
        # the adversary's two inputs: a sidecar-shaped object RAWC (1/1) over a file whose first RAWC is 5x4 (aspect 4/5),
        # and the same file with RAWC 1/1 after the first VIDF
        for k, tail in ((900, b""), (901, self._a4p2_block(b"RAWC", 32, {24: bytes((1, 0, 1, 0))}))):
            data = (self._a4p2_block(b"MLVI", 52) + self._a4p2_block(b"RAWI", 180, {16: (1920).to_bytes(2, "little")
                                                                                       + (1080).to_bytes(2, "little")})
                    + self._a4p2_block(b"RAWC", 32, {24: bytes((5, 0, 4, 0))}) + self._a4p2_block(b"VIDF", 64) + tail)
            files.append((tmp / f"c{k}.bin", data))
        for path, data in files:
            path.write_bytes(data)
        return files

    @staticmethod
    def _a4p2_producer(path: Path) -> str:
        try:
            got = gpm.read_clip_header(path)
        except gpm.Refusal as exc:
            return f"REFUSED {exc.code}"
        return f"SIZE {got['display_width']} {got['display_height']}"

    def test_r8_a4p2_the_app_reads_the_clip_file_header_as_the_producer_does(self):
        import shutil
        compiler = shutil.which("g++") or shutil.which("c++") or shutil.which("clang++")
        if not compiler:
            self.skipTest("SKIP no C++ compiler on PATH")
        source = ROOT / "tests" / "console" / "preview_evidence_clip_header_oracle.cpp"
        with tempfile.TemporaryDirectory() as tmp:
            exe = str(Path(tmp) / "preview_evidence_clip_header_oracle.exe")
            build = subprocess.run([compiler, "-std=c++17", "-O0", "-o", exe, str(source)],
                                   capture_output=True, text=True, timeout=300)
            self.assertEqual(build.returncode, 0, build.stderr)
            gen = Path(tmp) / "gen"
            gen.mkdir()
            files = self._a4p2_files(gen)
            app = []
            for at in range(0, len(files), 64):   # batches: the command line stays far below the Windows limit
                run = subprocess.run([exe, *[str(p) for p, _ in files[at:at + 64]]], capture_output=True, text=True,
                                     timeout=60)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                app += run.stdout.splitlines()
            producer = [self._a4p2_producer(p) for p, _ in files]
        self.assertEqual(len(app), len(files))
        disagree = [(p.name, a, b) for (p, _), a, b in zip(files, app, producer) if a != b]
        self.assertEqual(disagree, [])
        # the generator reaches every answer class, so agreement is not agreement on one path
        kinds = {line.split()[0] + (" " + line.split()[1] if line.startswith("REFUSED") else "") for line in producer}
        self.assertTrue({"SIZE", "REFUSED BAD_CLIP", "REFUSED BAD_ASPECT"} <= kinds, kinds)
        self.assertGreater(sum(1 for line in producer if line.startswith("SIZE")), 50)
        # the adversary's inputs: the file says 2400x1080 (RAWC 4/5 before the first VIDF) whatever comes after it, while
        # an object whose RAWC is 1/1 (a sidecar's, or the later block's) gives the digest size 1920x1080
        self.assertEqual(app[-2:], ["SIZE 2400 1080", "SIZE 2400 1080"])
        self.assertNotEqual((1920, 1080), (2400, 1080))

    def test_r8_a4p2_the_publish_path_binds_the_digest_size_to_the_clip_file(self):
        helper = _function_body(self.MAIN, "static QString previewEvidenceClipHeaderRefusal( const QString &clipPath, "
                                           "int digestWidth, int digestHeight )")
        self.assertIn("clipFile.read( static_cast<qint64>( preview_evidence::kProducerHeaderReadBytes ) )", helper)
        self.assertIn("preview_evidence::producerDisplaySizeFromHeader(", helper)
        self.assertIn("if( producer.width != digestWidth || producer.height != digestHeight )", helper)
        self.assertIn("PREVIEW_EVIDENCE_HEADER_UNBOUND", helper)
        # it runs at the measured phase's set-up, on the opened path, against the size the digests are taken at, and its
        # refusal is the one verdict finishPreviewEvidenceSession reads (the index-binding verdict and its generation)
        smoke = _function_body(self.MAIN, "int MainWindow::runGuiPlaybackSmoke(")
        size = smoke.index("preview_evidence::global().setClipDisplaySize( evidenceDisplaySize.width()")
        index = smoke.index("m_previewEvidenceIndexRefusal = previewEvidenceIndexBindingRefusal( m_pMlvObject );")
        at = smoke.index("m_previewEvidenceIndexRefusal = previewEvidenceClipHeaderRefusal(")
        self.assertLess(size, index)
        self.assertLess(index, at)
        self.assertIn("if( m_previewEvidenceIndexRefusal.isEmpty() )", smoke[at - 120:at])
        self.assertIn("inputInfo.absoluteFilePath(), evidenceDisplaySize.width(), evidenceDisplaySize.height() );",
                      smoke[at:at + 200])
        self.assertLess(at, smoke.index("programmaticPlay( \"gui-smoke-measured\""))
        finish = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        self.assertNotIn("previewEvidenceClipHeaderRefusal(", finish)   # it reads disk, so never at the session end
        self.assertIn('#include "PreviewEvidenceClipHeader.h"', self.MAIN)
        for pro in (ROOT / "platform" / "qt" / "MLVApp.pro", ROOT / "tests" / "gui" / "gui_tests.pro"):
            self.assertIn("PreviewEvidenceClipHeader.h", pro.read_text(encoding="utf-8"), str(pro))

    # r8 (adversary fc79fa4d pass-2 A15): the backend-info worker took a fixed 400 ms mutex allowance from the moment it
    # was first scheduled, so a worker scheduled after the session bound still entered the backend and ran a deferred
    # release. It now tries the mutex only while preview_evidence::backendInfoWorkerMayTry admits the instant against the
    # session's own start. tests/console/preview_evidence_worker_start_sweep.cpp drives that loop with a fake clock over
    # every worker start, mutex-free time and loop step; --old is the rule before r8.
    def _a15_sweep(self, *args: str, name: str = "preview_evidence_worker_start_sweep") -> str:
        import shutil
        compiler = shutil.which("g++") or shutil.which("c++") or shutil.which("clang++")
        if not compiler:
            self.skipTest("SKIP no C++ compiler on PATH")
        source = ROOT / "tests" / "console" / f"{name}.cpp"
        with tempfile.TemporaryDirectory() as tmp:
            exe = str(Path(tmp) / f"{name}.exe")
            build = subprocess.run([compiler, "-std=c++17", "-O0", "-o", exe, str(source)],
                                   capture_output=True, text=True, timeout=300)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([exe, *args], capture_output=True, text=True, timeout=120)
        return run.stdout + run.stderr

    def test_r8_a15_no_backend_entry_after_the_bound_for_any_worker_start(self):
        out = self._a15_sweep()
        self.assertIn("SWEEP_OK", out)
        self.assertRegex(out, r"points=(\d{5,})")
        self.assertIn("ADVERSARY_A15 entered=0", out)
        self.assertIn("LIVENESS_OK", out)

    def test_r8_a15_the_rule_before_r8_enters_the_backend_after_the_bound(self):
        out = self._a15_sweep("--old")
        self.assertIn("SWEEP_RED", out)
        self.assertIn("ADVERSARY_A15 entered=1 at_ms=520", out)

    def test_r8_a15_the_worker_loop_is_the_swept_loop(self):
        finish = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        thread = finish.index("std::thread(")
        lam = finish[thread:finish.index("(void)detachOrKeep( worker );", thread)]
        call = lam.index("answer->read = previewEvidenceReadBackendInfoInTime( &answer->info, &answer->answeredAtNs, "
                         "answer->gate,")
        self.assertEqual(" ".join(lam[call:lam.index(";", call) + 1].split()),
                         "answer->read = previewEvidenceReadBackendInfoInTime( &answer->info, &answer->answeredAtNs, "
                         "answer->gate, backendInfoStartedAtNs, backendInfoMutexWaitNs, backendInfoBoundNs );")
        self.assertNotIn("llrpGpuPlaybackReconGetBackendInfoWithin(", finish)   # only through the swept loop
        self.assertNotIn("backendInfoMutexWaitMs )", lam)   # no relative allowance that starts when the worker runs
        # r11: the worker runs the header's loop (the one both console sweeps drive), with the production clock,
        # backend call, wedge read and wait plugged in
        body = _function_body(self.MAIN, "static int previewEvidenceReadBackendInfoInTime( "
                                         "llrpGpuPlaybackReconBackendInfo_t *info,")
        self.assertNotIn("for( ;; )", body)
        self.assertIn("return preview_evidence::readBackendInfoInTime(\n        gate, startedAtNs, mutexWaitNs, boundNs,",
                      body)
        self.assertIn("[]() { return previewEvidenceSteadyNowNs(); }", body)
        self.assertIn("std::chrono::steady_clock::now().time_since_epoch()",
                      _function_body(self.MAIN, "static std::int64_t previewEvidenceSteadyNowNs()"))
        # r17 (3f565770 A1): the backend call takes the mutex only if free and runs mayEnter under it
        # r19 (bbb82791 A1): it is handed the checks struct; r20 (806ed385 A1): mayEnter only (no backend call follows)
        self.assertIn("[info, answeredAtNs]( const preview_evidence::BackendInfoCallChecks &checks ) {   "
                      "// the mutex only if free", body)
        self.assertNotIn("decltype", body)   # app_play_scan refuses a type-of operator in MainWindow.cpp
        self.assertIn("[]() { return llrpGpuPlaybackReconWedged() != 0; }", body)
        self.assertIn("std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );", body)
        self.assertEqual(body.count("llrpGpuPlaybackReconGetBackendInfoGated("), 1)
        self.assertEqual(body.count("llrpGpuPlaybackReconGetBackendInfoWithin("), 0)
        loop = _function_body(self.DEADLINE, "int readBackendInfoInTime( BackendInfoEntryGate &gate,")
        loop = loop[loop.index("for( ;; )"):]
        self.assertIn("if( !backendInfoWorkerMayTry( now(), startedAtNs, mutexWaitNs, boundNs ) )\n"
                      "            return 0;", loop)
        self.assertLess(loop.index("backendInfoWorkerMayTry("),
                        loop.index("tryBackend( static_cast<const BackendInfoCallChecks &>( checks ) )"))
        self.assertIn("if( wedged() ) return 0;", loop)
        self.assertEqual(loop.count("tryBackend("), 1)
        self.assertLess(self.MAIN.index("static int previewEvidenceReadBackendInfoInTime("),
                        self.MAIN.index("bool MainWindow::finishPreviewEvidenceSession()"))
        # the times it checks are the session's own: the start taken before the thread, the same bound the GUI waits on
        self.assertLess(finish.index("const auto backendInfoStartedAt = std::chrono::steady_clock::now();"), thread)
        self.assertIn("const std::int64_t backendInfoStartedAtNs = std::chrono::duration_cast<std::chrono::nanoseconds>(",
                      finish[:thread])
        self.assertIn("const std::int64_t backendInfoBoundNs = std::int64_t( backendInfoBoundMs ) * 1000000;",
                      finish[:thread])
        deadline = (ROOT / "platform" / "qt" / "PreviewEvidenceDeadline.h").read_text(encoding="utf-8")
        self.assertIn("inline bool backendInfoWorkerMayTry( std::int64_t nowNs, std::int64_t startedAtNs,", deadline)

    # r11 (luna r10 on d44c2803, A15 remained): backendInfoWorkerMayTry alone was a check-then-act. A worker could pass it
    # at 399 ms, be descheduled across the 500 ms bound, and then call the backend, whose first trylock skips every check
    # and runs the queued deferred releases, after the session end had given up. The worker now claims an entry gate
    # between the bound check and each call, and the session end revokes it when the bound passes with no answer.
    # tests/console/preview_evidence_worker_pause_sweep.cpp injects a pause after the bound check and after the claim;
    # --old is the r8 loop as d44c2803 shipped it.
    def test_r11_a15_no_backend_entry_after_the_session_end_gave_up_whatever_the_pause(self):
        out = self._a15_sweep(name="preview_evidence_worker_pause_sweep")
        self.assertIn("HEADER_GATE=1 rule=gate", out)
        self.assertIn("PAUSE_SWEEP_OK", out)
        self.assertRegex(out, r"points=(\d{6,})")
        self.assertIn("unaccounted=0 strict_failures=0", out)
        self.assertIn("LUNA_A15 entered=0", out)
        self.assertIn("LIVENESS_OK", out)

    # r17 (adversary 3f565770 A1): the claim-to-call pause was exempt from STRICT. A worker that claimed at 399 ms, paused
    # 102 ms and found the mutex free at 501 ms entered the backend (its try-lock ran the deferred releases) after the
    # session end revoked and wedged at 500 ms. The entry decision is now re-made under the backend mutex, before any
    # deferred release: the bound and the claim are read again there (llrpGpuPlaybackReconGetBackendInfoGated).
    def test_r17_a1_no_backend_entry_after_the_revoke_even_with_a_pause_after_the_claim(self):
        out = self._a15_sweep(name="preview_evidence_worker_pause_sweep")
        self.assertIn("SOL_A1 entered=0", out)
        self.assertIn("unaccounted=0 strict_failures=0", out)
        self.assertIn("PAUSE_SWEEP_OK", out)

    def test_r17_a1_the_entry_check_runs_under_the_backend_mutex_before_the_deferred_releases(self):
        llrawproc = (ROOT / "src" / "mlv" / "llrawproc" / "llrawproc.c").read_text(encoding="utf-8")
        sig = self._gated_sig()
        self.assertEqual(llrawproc.count(sig), 2)   # the GPU loader build and the build without it
        body = llrawproc[llrawproc.index(sig):]
        body = body[:body.index("\n}\n")]
        lock = body.index("if(pthread_mutex_trylock(&g_llrawproc_gpu_recon_backend_mutex) != 0) return 0;")
        check = body.index("read = !llrpGpuPlaybackReconWedged() && may_enter && may_enter(ctx);")
        # r20 (806ed385 A1): no deferred release and no describe in this read: the fields only
        self.assertNotIn("drain_deferred", body)
        self.assertNotIn("fill_backend_info(", body)
        fill = body.index("llrawproc_gpu_recon_fill_backend_fields(info);")
        self.assertIn("if(read)\n    {\n        llrawproc_gpu_recon_fill_backend_fields(info);", body)   # refused: no fill
        self.assertIn("        if(answered) answered(ctx);\n    }", body)
        stamp = body.index("if(answered) answered(ctx);")
        unlock = body.rindex("pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);")
        self.assertLess(lock, check)
        self.assertLess(check, fill)
        self.assertLess(fill, stamp)
        self.assertLess(stamp, unlock)
        self.assertNotIn("pthread_mutex_lock(", body)
        self.assertNotIn("Sleep(", body)
        self.assertIn("#define PREVIEW_EVIDENCE_BACKEND_INFO_ENTRY_UNDER_LOCK 1", self.DEADLINE)
        reader = _function_body(self.MAIN, "static int previewEvidenceReadBackendInfoInTime(")
        self.assertIn("llrpGpuPlaybackReconGetBackendInfoGated(", reader)
        self.assertNotIn("llrpGpuPlaybackReconGetBackendInfoWithin(", reader)

    # r17 (adversary 57fe0914 A2): the answer was stamped after gate.release() and the wrapper's return, so a worker
    # descheduled there turned a read that returned at 498 ms into a 501 ms stamp and a late verdict. The stamp is now
    # taken under the backend mutex, right after the info is filled, by the backend's own answered callback.
    def test_r17_57fe0914_a2_the_answer_is_stamped_under_the_mutex_when_the_read_returns(self):
        reader = _function_body(self.MAIN, "static int previewEvidenceReadBackendInfoInTime(")
        self.assertIn("*static_cast<Ctx *>( c )->answeredAtNs = previewEvidenceSteadyNowNs();", reader)
        finish = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        worker = finish[finish.index("std::thread *worker = new std::thread("):finish.index("backendInfoStarted = true;")]
        self.assertIn("&answer->answeredAtNs", worker)
        self.assertIn("if( !answer->read ) answer->answeredAtNs = previewEvidenceSteadyNowNs();", worker)

    # r19 (adversary bbb82791 A1): mayEnter was one load that decided every deferred release. It passed at 399 ms, the
    # worker paused past the session end's revoke at 500 ms, and the first release started at 501 ms (the revoke had
    # reported a read in flight that had not started). Each deferred release now STARTS by the entry gate's swap
    # claimed -> releasing (after the bound is read again), the atomic the revoke swaps, so no release starts after it.
    # The pause sweep adds pause C (after mayEnter or a release, before the next start) and pause D (after a start,
    # before its call), 1 or 2 releases, and a 450 ms release.
    # r20 (adversary 806ed385 A1, Dot B1): a granted start is not the call. The release won its swap at 399 ms, the worker
    # paused (pause D) past the revoke at 500 ms and made the backend call at 501 ms. The read now makes no backend call
    # at all (no deferred release, no describe), and the sweep's PHYSICAL count fails any backend entry after the end.
    @staticmethod
    def _gated_sig() -> str:
        return ("int llrpGpuPlaybackReconGetBackendInfoGated(llrpGpuPlaybackReconBackendInfo_t * info,\n"
                "                                           llrpGpuPlaybackReconBackendInfoEntryFn may_enter,\n"
                "                                           llrpGpuPlaybackReconBackendInfoAnsweredFn answered, void * ctx)\n{")

    def test_r19_bbb82791_a1_no_release_starts_after_the_revoke_whatever_the_pause(self):
        out = self._a15_sweep(name="preview_evidence_worker_pause_sweep")
        self.assertIn("HEADER_RELEASE_CLAIM=0", out)
        self.assertIn("HEADER_NO_BACKEND_CALL=1", out)
        self.assertIn("SOL_BBB82791_A1 started=0", out)
        self.assertIn("unaccounted=0 strict_failures=0", out)
        self.assertIn("PAUSE_SWEEP_OK", out)
        self.assertIn("LIVENESS_OK", out)
        self.assertRegex(out, r"points=(\d{7,})")

    def test_r19_bbb82791_a1_the_r8_loop_starts_a_release_after_the_revoke(self):
        out = self._a15_sweep("--old", name="preview_evidence_worker_pause_sweep")
        self.assertIn("PAUSE_SWEEP_RED", out)
        self.assertIn("SOL_BBB82791_A1 started=1 at_ms=501", out)

    def test_r20_806ed385_a1_no_backend_entry_after_the_session_end_whatever_was_claimed(self):
        out = self._a15_sweep(name="preview_evidence_worker_pause_sweep")
        self.assertIn("SOL_806ED385_A1 entered_after_end=0", out)
        self.assertIn("in_flight_accounted=0 liveness_failures=0 physical_failures=0", out)
        self.assertIn("PAUSE_SWEEP_OK", out)
        old = self._a15_sweep("--old", name="preview_evidence_worker_pause_sweep")
        self.assertIn("SOL_806ED385_A1 entered_after_end=1 at_ms=501", old)
        self.assertRegex(old, r"physical_failures=[1-9]")

    def test_r20_806ed385_a1_the_gated_read_makes_no_backend_call(self):
        llrawproc = (ROOT / "src" / "mlv" / "llrawproc" / "llrawproc.c").read_text(encoding="utf-8")
        self.assertNotIn("drain_deferred_releases_gated_locked", llrawproc)
        fields = _function_body(llrawproc, "static void llrawproc_gpu_recon_fill_backend_fields(")
        for call in ("describe", "release_token", "drain_deferred", "->create(", "->destroy("):
            self.assertNotIn(call, fields)
        info = _function_body(llrawproc, "static void llrawproc_gpu_recon_fill_backend_info(")
        self.assertLess(info.index("llrawproc_gpu_recon_fill_backend_fields(info);"),
                        info.index("description = g->describe(g->backend);"))
        gate = self.DEADLINE[self.DEADLINE.index("class BackendInfoEntryGate"):]
        gate = gate[:gate.index("\n};\n")]
        for gone in ("beginRelease", "endRelease", "kReleasing"):
            self.assertNotIn(gone, gate)
        self.assertIn("const bool inside = seen == kClaimed;", gate)
        self.assertNotIn("mayRelease", self.DEADLINE)
        self.assertIn("#define PREVIEW_EVIDENCE_BACKEND_INFO_NO_BACKEND_CALL 1", self.DEADLINE)
        self.assertNotIn("#define PREVIEW_EVIDENCE_BACKEND_INFO_RELEASE_CLAIM", self.DEADLINE)
        reader = _function_body(self.MAIN, "static int previewEvidenceReadBackendInfoInTime(")
        self.assertNotIn("mayRelease", reader)
        self.assertNotIn("released()", reader)
        # the session end reads only what the field copy fills (the description is never part of the evidence)
        finish = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        self.assertNotIn("backendInfo.description", finish)

    def test_r11_a15_the_r8_loop_enters_the_backend_after_the_bound_under_a_pause(self):
        out = self._a15_sweep("--old", name="preview_evidence_worker_pause_sweep")
        self.assertIn("PAUSE_SWEEP_RED", out)
        self.assertIn("LUNA_A15 entered=1 at_ms=501", out)

    def test_r11_a15_the_claim_is_between_the_bound_check_and_the_call_and_the_bound_revokes_it(self):
        loop = _function_body(self.DEADLINE, "int readBackendInfoInTime( BackendInfoEntryGate &gate,")
        check = loop.index("backendInfoWorkerMayTry(")
        claim = loop.index("if( !gate.claim() )")
        call = loop.index("const bool answered = tryBackend( static_cast<const BackendInfoCallChecks &>( checks ) );")
        release = loop.index("gate.release();")
        self.assertLess(check, claim)
        self.assertLess(claim, call)
        self.assertLess(call, release)
        self.assertLess(release, loop.index("if( answered ) return 1;"))
        self.assertIn("#define PREVIEW_EVIDENCE_BACKEND_INFO_ENTRY_GATE 1", self.DEADLINE)
        finish = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        self.assertIn("preview_evidence::BackendInfoEntryGate gate;", finish)
        wait = finish.index("preview_evidence::waitBackendInfoAnswer(")
        revoke = finish.index("? answer->gate.revoke() : preview_evidence::BackendInfoEntry::NotEntered;")
        self.assertIn("( backendInfoStarted && !backendInfoAnswered )", finish[wait:revoke])
        self.assertLess(wait, revoke)
        self.assertLess(revoke, finish.index("if( backendInfoStarted && !backendInfoAnswered ) llrpGpuPlaybackReconSetWedged( 1 );"))
        self.assertLess(revoke, finish.index("writer.abandon( backendInfoStarted"))
        self.assertLess(revoke, finish.index("backendInfo = answer->info;"))

    def test_r6_a17_the_wait_is_on_an_absolute_deadline_taken_before_the_thread(self):
        finish = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        deadline = finish.index("const auto backendInfoDeadline = backendInfoStartedAt + ")
        start = finish.index("const auto backendInfoStartedAt = std::chrono::steady_clock::now();")
        thread = finish.index("std::thread(")
        self.assertLess(start, deadline)
        self.assertLess(deadline, thread)
        self.assertNotIn("answered.wait_for(", finish)
        self.assertIn("backendInfoDeadline )", finish[finish.index("preview_evidence::waitBackendInfoAnswer("):])
        stamp = finish.index("answer->answeredAtNs = ")
        self.assertLess(stamp, finish.index("answer->finished.store( true, std::memory_order_release );"))
        self.assertIn("preview_evidence::backendInfoVerdict(", finish)
        self.assertIn('#include "PreviewEvidenceDeadline.h"', self.MAIN)

    # r13 (r12 OPEN, the class of PLAYBACK-BACKEND-PROBE-WAIT-WALL-CLOCK-1): answered.wait_until( backendInfoDeadline )
    # is std::future::wait_until on a steady deadline, which MinGW libstdc++ converts at entry into a system_clock one: a
    # wall clock set back 60 s during the wait held the GUI thread 60 s past the 500 ms bound.
    # tests/console/preview_evidence_answer_wait_sweep.cpp drives preview_evidence::waitBackendInfoAnswer with a fake clock
    # over the read's stamp (0..1000 ms by 25 and 500 ms +-1 ns), the stamp-to-publication gap, the oversleep and a 60 s
    # wall step back; --old is the future's wait as 6c80fedd ran it, --publish-stamp the first r13 head's rule (9d02f706).
    def test_r13_the_answer_wait_follows_the_steady_clock_for_every_answer_oversleep_and_wall_step(self):
        out = self._a15_sweep(name="preview_evidence_answer_wait_sweep")
        self.assertIn("HEADER_STEADY_WAIT=1 rule=steady", out)
        self.assertIn("WAIT_SWEEP_OK points=2160 bound_failures=0 sound_failures=0 live_failures=0 kind_failures=0", out)
        self.assertIn("WALL_STEP_60S returned_ms=500", out)
        self.assertIn("A2_TIMELY_LATE_WAKE accepted=1 returned_after_deadline=1", out)

    def test_r13_the_future_wait_is_held_by_a_wall_clock_step(self):
        out = self._a15_sweep("--old", name="preview_evidence_answer_wait_sweep")
        self.assertIn("WAIT_SWEEP_RED", out)
        self.assertIn("WALL_STEP_60S returned_ms=60500", out)
        self.assertRegex(out, r"bound_failures=[1-9]")

    def test_r13_pass1_a2_an_after_publication_stamp_refuses_a_timely_read(self):
        # adversary 9d02f706 A2: stamped 498 ms, published 499 ms, the stamp after the store delayed past the deadline,
        # the waiter woke at 501 ms: the first r13 head called that answer late
        out = self._a15_sweep("--publish-stamp", name="preview_evidence_answer_wait_sweep")
        self.assertIn("HEADER_STEADY_WAIT=1 rule=publish-stamp", out)
        self.assertIn("WAIT_SWEEP_RED", out)
        self.assertRegex(out, r"live_failures=[1-9]")
        self.assertIn("A2_TIMELY_LATE_WAKE accepted=0 returned_after_deadline=1", out)

    def test_r13_the_session_end_waits_only_through_the_swept_steady_wait(self):
        self.assertEqual([], _answer_wait_reasons(self.MAIN, self.DEADLINE))
        self.assertNotIn("#include <future>", self.MAIN)   # nothing in MainWindow.cpp waits on a future any more
        self.assertIn('#include "DetachedThread.h"', self.DEADLINE)
        self.assertIn("#define PREVIEW_EVIDENCE_BACKEND_INFO_STEADY_WAIT 2", self.DEADLINE)   # 2: the read's own stamp
        for pro in (ROOT / "platform" / "qt" / "MLVApp.pro", ROOT / "tests" / "gui" / "gui_tests.pro"):
            self.assertIn("DetachedThread.h", pro.read_text(encoding="utf-8"), str(pro))

    def test_r13_each_answer_wait_mutant_is_reported(self):
        main, deadline = self.MAIN, self.DEADLINE
        call = main[main.index("preview_evidence::waitBackendInfoAnswer("):]
        call = call[:call.index("backendInfoDeadline )") + len("backendInfoDeadline )")]
        store = "answer->finished.store( true, std::memory_order_release );"
        # r17 (57fe0914 A2): a read is stamped under the backend mutex; the worker stamps only a loop with no read
        stamp_line = "if( !answer->read ) answer->answeredAtNs = previewEvidenceSteadyNowNs();"
        late = "return answeredAt() <= deadline ? BackendInfoWait::AnsweredInTime : BackendInfoWait::AnsweredLate;"
        self.assertIn(stamp_line, main)
        mutants = {
            "the future's wait": (main.replace(call, "answered.wait_until( backendInfoDeadline ) == "
                                                     "std::future_status::ready", 1), deadline),
            "stamp after the store": (main.replace(stamp_line + "\n", "", 1).replace(store, store + "\n" + stamp_line, 1),
                                      deadline),
            "relaxed store": (main.replace(store, store.replace("release", "relaxed"), 1), deadline),
            "late reads ready": (main.replace(
                "backendInfoWait == preview_evidence::BackendInfoWait::AnsweredInTime;",
                "backendInfoWait != preview_evidence::BackendInfoWait::NoAnswer;", 1), deadline),
            "wedge on a late answer": (main.replace(
                "if( backendInfoStarted && !backendInfoAnswered ) llrpGpuPlaybackReconSetWedged( 1 );",
                "if( backendInfoStarted && !backendInfoReady ) llrpGpuPlaybackReconSetWedged( 1 );", 1), deadline),
            "an after-publication stamp (9d02f706)": (main.replace(
                store, store + "\n            answer->published.stampAfterPublishing();", 1), deadline),
            "helper accepts a late answer": (main, deadline.replace(
                late, "return BackendInfoWait::AnsweredInTime;", 1)),
            "helper reads the stamp unseen": (main, deadline.replace(
                "if( !finished() ) return BackendInfoWait::NoAnswer;", "", 1)),
            "helper waits on a future": (main, deadline.replace(late, "(void)std::future<void>().wait_until( deadline );\n"
                                                                      "    " + late, 1)),
        }
        for name, (m, d) in mutants.items():
            with self.subTest(mutant=name):
                self.assertNotEqual((m, d), (main, deadline))
                self.assertNotEqual([], _answer_wait_reasons(m, d))
        # a comment that names the old wait is not a wait
        commented = main.replace(store, store + " // not answered.wait_until( backendInfoDeadline )", 1)
        self.assertEqual([], _answer_wait_reasons(commented, deadline))

    # r6 (adversary 8b07f68d A1): openMlvSet opens the clip twice (the import, then showFileInEditor's openMlv). The
    # pre-open guard used to be released by the first open's stamp, so the second loader read bytes no guard held. It now
    # spans every open inside the smoke's openMlvSet, and the evidence refuses an open guard not taken under it.
    def test_r6_a1_the_pre_open_guard_spans_every_open_of_the_set(self):
        stamp = _function_body(self.MAIN, "void MainWindow::recordClipOpenSourceStamp(")
        self.assertNotIn("m_clipPreOpenGuard.reset();", stamp)
        self.assertIn("m_clipOpenSourceGuardPreOpenCovered = false;", stamp)
        covered = stamp.index("m_clipOpenSourceGuardPreOpenCovered = true;")
        self.assertLess(stamp.index("m_clipPreOpenGuard->covers( m_pMlvObject->file, m_pMlvObject->filenum )"), covered)
        self.assertLess(stamp.index("m_clipOpenSourceGuardPreOpenCovered = false;"), covered)
        free = _function_body(self.MAIN, "bool MainWindow::freeActiveMlvObjectAfterLifecycleBarrier(")
        self.assertIn("m_clipOpenSourceGuardPreOpenCovered = false;", free)
        guard = _function_body(self.MAIN, "QString MainWindow::previewEvidenceSourceGuardRefusal(")
        self.assertIn("if( !m_clipOpenSourceGuardPreOpenCovered )", guard)
        self.assertIn("SOURCE_NOT_HELD (the loaded clip was not held from before its open)", guard)
        smoke = _function_body(self.MAIN, "int MainWindow::runGuiPlaybackSmoke(")
        opened = smoke.index("openMlvSet( QStringList() << inputInfo.absoluteFilePath() );")
        self.assertIn("m_clipPreOpenGuard.reset();", smoke[opened:opened + 200])   # released after the whole set
        header = (ROOT / "platform" / "qt" / "MainWindow.h").read_text(encoding="utf-8")
        self.assertIn("bool m_clipOpenSourceGuardPreOpenCovered = false;", header)

    # r6 (adversary 8b07f68d A3): a clip opened after the session registered A (a drop during the event pump) replaces
    # the object and bumps the lifecycle generation; the session end refuses to publish anything then.
    def test_r6_a3_the_session_end_refuses_a_clip_other_than_the_registered_one(self):
        smoke = _function_body(self.MAIN, "int MainWindow::runGuiPlaybackSmoke(")
        reg = smoke.index("preview_evidence::global().setClip( QStringLiteral( \"A\" ), loadedToken );")
        obj = smoke.index("m_previewEvidenceClipObject = static_cast<const void *>( m_pMlvObject );")
        gen = smoke.index("m_previewEvidenceClipGeneration = static_cast<quint64>( m_clipLifecycleBarrier.generation() );")
        self.assertLess(smoke.index("previewEvidenceSourceGuardRefusal()"), obj)
        self.assertLess(obj, reg)
        self.assertLess(gen, reg)
        finish = _function_body(self.MAIN, "bool MainWindow::finishPreviewEvidenceSession(")
        at = finish.index("m_previewEvidenceClipObject != static_cast<const void *>( m_pMlvObject )")
        self.assertIn("m_previewEvidenceClipGeneration != static_cast<quint64>( m_clipLifecycleBarrier.generation() )",
                      finish[at:at + 300])
        self.assertIn("PREVIEW_EVIDENCE_CLIP_REPLACED", finish[at:at + 600])
        self.assertIn("writer.abandon(", finish[at:at + 600])
        self.assertLess(at, finish.index("writer.end()"))
        header = (ROOT / "platform" / "qt" / "MainWindow.h").read_text(encoding="utf-8")
        self.assertIn("const void *m_previewEvidenceClipObject = nullptr;", header)
        self.assertIn("quint64 m_previewEvidenceClipGeneration = 0;", header)

    # r5 (adversary 8b07f68d A5): the runner's evidence-path guard, EXECUTED. Every file the runner itself writes is an
    # owned output, and two spellings of one file (a junction or symlink on the way) compare equal.
    def _runner_guard(self, output: str, evidence: str, window: str = "", crop: str = "", root: str = "",
                      trace: str = "", cwd: str | None = None) -> str:
        import shutil
        pwsh = shutil.which("pwsh")
        if not pwsh:
            self.skipTest("SKIP no pwsh")
        text = (ROOT / "tools" / "profiling" / "run-release-gui-smoke.ps1").read_text(encoding="utf-8")
        start = text.index("if ($AdditionalArgs.Count -gt 0) {")
        block = text[start:text.index("    $arguments += $AdditionalArgs", start)] + "}\n"

        def q(s: str) -> str:
            return "'" + s.replace("'", "''") + "'"
        script = ("$ErrorActionPreference = 'Stop'\n"
                  f"$outputPath = {q(output)}\n$StageLog = ''; $stageLogPath = $null\n"
                  "$CaptureScreenshot = $false; $screenshotPath = $null\n"
                  f"$windowScreenshotPath = {q(window) if window else '$null'}\n"
                  f"$fpsStatusCropPath = {q(crop) if crop else '$null'}\n"
                  f"$root = {q(root) if root else q(str(ROOT))}\n"
                  f"$TracePath = {q(trace)}\n"
                  f"$AdditionalArgs = @('--preview-evidence', {q(evidence)})\n"
                  "try {\n" + block + "'ADMITTED' } catch { 'REFUSED ' + $_.Exception.Message }\n")
        proc = subprocess.run([pwsh, "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True,
                              text=True, timeout=120, cwd=cwd)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return proc.stdout.strip()

    def _alias_dir(self, real: Path, alias: Path) -> None:
        if os.name == "nt":
            subprocess.run(["cmd", "/c", "mklink", "/J", str(alias), str(real)], check=True, capture_output=True)
        else:
            os.symlink(real, alias, target_is_directory=True)

    def test_r5_a5_a_distinct_evidence_path_is_admitted(self):
        with tempfile.TemporaryDirectory() as t:
            got = self._runner_guard(str(Path(t) / "result.json"), str(Path(t) / "evidence.jsonl"))
        self.assertEqual(got, "ADMITTED")

    def test_r5_a5_the_run_log_snapshot_is_an_owned_output(self):
        with tempfile.TemporaryDirectory() as t:
            out = Path(t) / "result.json"
            got = self._runner_guard(str(out), str(out) + ".run.log")
        self.assertTrue(got.startswith("REFUSED PREVIEW_EVIDENCE_OUTPUT_PATH_SHARED"), got)

    def test_r5_a5_the_window_screenshot_and_fps_crop_are_owned_outputs(self):
        with tempfile.TemporaryDirectory() as t:
            window, crop = Path(t) / "a-window.png", Path(t) / "a-fps-status.png"
            for target in (window, crop):
                got = self._runner_guard(str(Path(t) / "result.json"), str(target), str(window), str(crop))
                self.assertTrue(got.startswith("REFUSED PREVIEW_EVIDENCE_OUTPUT_PATH_SHARED"), (target, got))

    def test_r5_a5_a_junction_spelling_of_the_output_is_refused_both_ways(self):
        with tempfile.TemporaryDirectory() as t:
            real, alias = Path(t) / "real", Path(t) / "alias"
            real.mkdir()
            self._alias_dir(real, alias)
            via_evidence = self._runner_guard(str(real / "result.json"), str(alias / "result.json"))
            via_output = self._runner_guard(str(alias / "result.json"), str(real / "result.json"))
            nested = self._runner_guard(str(real / "result.json"), str(alias / "." / "result.json"))
        for got in (via_evidence, via_output, nested):
            self.assertTrue(got.startswith("REFUSED PREVIEW_EVIDENCE_OUTPUT_PATH_SHARED"), got)

    # r14 (adversary 57fe0914 A3): a SUBST drive is an alias with no LinkTarget, so R:/result.json and
    # C:/scratch/result.json compared unequal and the app's evidence could overwrite the runner's -Output
    def test_r14_a3_a_subst_drive_spelling_of_the_output_is_refused_both_ways(self):
        if os.name != "nt":
            self.skipTest("SKIP SUBST drives are a Windows feature")
        import string
        used = set(os.listdrives()) if hasattr(os, "listdrives") else set()
        free = [d for d in reversed(string.ascii_uppercase[3:])
                if f"{d}:\\" not in used and not os.path.exists(f"{d}:\\")]
        if not free:
            self.skipTest("SKIP no free drive letter for a SUBST alias")
        letter = free[0] + ":"
        with tempfile.TemporaryDirectory() as t:
            real = Path(t) / "scratch"
            real.mkdir()
            made = subprocess.run(["subst", letter, str(real)], capture_output=True, text=True,
                                  creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            if made.returncode != 0:
                self.skipTest(f"SKIP subst refused: {made.stdout} {made.stderr}")
            try:
                via_evidence = self._runner_guard(str(real / "result.json"), letter + "\\result.json")
                via_output = self._runner_guard(letter + "\\result.json", str(real / "result.json"))
                admitted = self._runner_guard(str(real / "result.json"), letter + "\\evidence.jsonl")
            finally:
                subprocess.run(["subst", letter, "/D"], capture_output=True,
                               creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        for got in (via_evidence, via_output):
            self.assertTrue(got.startswith("REFUSED PREVIEW_EVIDENCE_OUTPUT_PATH_SHARED"), got)
        self.assertEqual(admitted, "ADMITTED")

    # r7 (adversary 8b07f68d A5 residue): an 8.3 short-name spelling of a directory on the way is the same file too.
    # GetFullPath keeps the short spelling, so the guard must expand it (GetLongPathNameW on the longest existing prefix).
    def test_r7_a5_an_8dot3_short_name_spelling_of_the_output_is_refused_both_ways(self):
        if os.name != "nt":
            self.skipTest("SKIP 8.3 short names are a Windows file-system feature")
        import ctypes

        def short_of(p: Path) -> str:
            buf = ctypes.create_unicode_buffer(32768)
            n = ctypes.windll.kernel32.GetShortPathNameW(str(p), buf, 32768)
            return buf.value if 0 < n < 32768 else str(p)
        with tempfile.TemporaryDirectory() as t:
            real = Path(t) / "preview-evidence-long-directory-name"
            real.mkdir()
            short = Path(short_of(real))
            if short.name.lower() == real.name.lower():
                self.skipTest("SKIP this volume makes no 8.3 short names")
            via_evidence = self._runner_guard(str(real / "result.json"), str(short / "result.json"))
            via_output = self._runner_guard(str(short / "result.json"), str(real / "result.json"))
            run_log = self._runner_guard(str(real / "result.json"), str(short / "result.json.run.log"))
            (real / "result.json").write_text("{}", encoding="utf-8")
            existing = self._runner_guard(str(short / "result.json"), str(real / "result.json"))
            distinct = self._runner_guard(str(short / "result.json"), str(real / "evidence.jsonl"))
        for got in (via_evidence, via_output, run_log, existing):
            self.assertTrue(got.startswith("REFUSED PREVIEW_EVIDENCE_OUTPUT_PATH_SHARED"), got)
        self.assertEqual(distinct, "ADMITTED")

    # r20 (806ed385 A2 class): a trailing dot or space on the evidence leaf opens the same file (Win32 drops them).
    # pwsh 7's [IO.Path]::GetFullPath drops them, as it expands an 8.3 short name (806ed385 A3, pinned by the r7 test).
    def test_r20_806ed385_a_trailing_dot_or_space_spelling_of_the_output_is_refused(self):
        if os.name != "nt":
            self.skipTest("SKIP Win32 path normalization")
        with tempfile.TemporaryDirectory() as t:
            out = str(Path(t) / "result.json")
            for tail in (".", " ", "..", ". "):
                got = self._runner_guard(out, out + tail)
                self.assertTrue(got.startswith("REFUSED PREVIEW_EVIDENCE_OUTPUT_PATH_SHARED"), (tail, got))

    # r7 (adversary fc79fa4d A2): the app runs in the repo root ($root, the launch's WorkingDirectory) and makes a
    # relative --preview-evidence absolute there (main.cpp), so the guard resolves it there too, never in the caller's
    # directory; both the separate and the = spelling.
    def test_r7_a2_a_relative_evidence_path_is_resolved_where_the_app_runs(self):
        with tempfile.TemporaryDirectory() as t:
            repo, caller = Path(t) / "repo", Path(t) / "caller"
            repo.mkdir()
            caller.mkdir()
            shared = self._runner_guard(str(repo / "result.json"), "result.json", root=str(repo), cwd=str(caller))
            nested = self._runner_guard(str(repo / "out" / "result.json"), "out/../out/result.json", root=str(repo),
                                        cwd=str(caller))
            elsewhere = self._runner_guard(str(caller / "result.json"), "result.json", root=str(repo), cwd=str(caller))
        for got in (shared, nested):
            self.assertTrue(got.startswith("REFUSED PREVIEW_EVIDENCE_OUTPUT_PATH_SHARED"), got)
        self.assertEqual(elsewhere, "ADMITTED")
        runner = (ROOT / "tools" / "profiling" / "run-release-gui-smoke.ps1").read_text(encoding="utf-8")
        self.assertIn("$startInfo.WorkingDirectory = $root", runner)

    # r7 (adversary fc79fa4d A3): -TracePath is a file the runner writes (the hash trace), so it is an owned output too.
    def test_r7_a3_the_trace_path_is_an_owned_output(self):
        with tempfile.TemporaryDirectory() as t:
            trace = Path(t) / "evidence.jsonl"
            got = self._runner_guard(str(Path(t) / "result.json"), str(trace), trace=str(trace))
            other = self._runner_guard(str(Path(t) / "result.json"), str(trace), trace=str(Path(t) / "trace.jsonl"))
        self.assertTrue(got.startswith("REFUSED PREVIEW_EVIDENCE_OUTPUT_PATH_SHARED"), got)
        self.assertEqual(other, "ADMITTED")

    # r18 (adversary 57fe0914 A4): the evidence file may not be a folder on the way to another path of the run (the
    # writer creates it as a file, so an output below it can no longer be made), nor a name the loader opens as a part
    # of a clip input (src/mlv/video_mlv.c: the last two characters replaced by 00, 01, ...). The rule is the pure
    # preview_evidence::destinationRefusal (platform/qt/PreviewEvidenceDestination.h);
    # tests/console/preview_evidence_destination_oracle.cpp runs it over generated keys and every verdict must equal
    # _dest_oracle below. The keys are synthetic strings (nothing is opened); each clip-style one sits under
    # tests/fixtures/clips.
    _DEST_KINDS = ("SAME_FILE", "INSIDE_OUTPUT_DIR", "ANCESTOR_OF_FILE", "ANCESTOR_OF_DIR", "INPUT_PART_NAME")
    _DEST_ROWS = (
        # (evidence, files, dirs, inputs, verdict, index)
        ("c:/scratch/new", [], ["c:/scratch/new/stills"], [], "ANCESTOR_OF_DIR", 0),   # the adversary's first input
        ("c:/w/tests/fixtures/clips/a.m00", ["c:/w/tests/fixtures/clips/a.mlv"], [],
         ["c:/w/tests/fixtures/clips/a.mlv"], "INPUT_PART_NAME", 0),                    # the adversary's chunk shape
        ("c:/w/tests/fixtures/clips/a.m98", ["", "c:/w/tests/fixtures/clips/a.mlv"], [],
         ["", "c:/w/tests/fixtures/clips/a.mlv"], "INPUT_PART_NAME", 1),
        ("c:/w/tests/fixtures/clips/a.m0x", [], [], ["c:/w/tests/fixtures/clips/a.mlv"], "ADMITTED", -1),
        ("c:/w/tests/fixtures/clips/b.m00", [], [], ["c:/w/tests/fixtures/clips/a.mlv"], "ADMITTED", -1),
        ("c:/scratch/new", ["c:/scratch/new/shot.png"], [], [], "ANCESTOR_OF_FILE", 0),
        ("c:/scratch/new", ["c:/scratch/new"], ["c:/scratch/new"], [], "SAME_FILE", 0),
        ("c:/scratch/new/e.jsonl", [], ["c:/scratch/new"], [], "INSIDE_OUTPUT_DIR", 0),
        ("c:/scratch/ne", [], ["c:/scratch/new/stills"], [], "ADMITTED", -1),   # a name prefix is not a folder
        ("c:/scratch/newer", [], ["c:/scratch/new"], [], "ADMITTED", -1),
        ("c:/scratch/e.jsonl", ["c:/scratch/shot.png"], ["c:/scratch/stills"], ["c:/w/tests/fixtures/clips/a.mlv"],
         "ADMITTED", -1),
    )

    @staticmethod
    def _dest_oracle(evidence: str, files: list[str], dirs: list[str], inputs: list[str]) -> tuple[str, int]:
        def at_or_under(inner: str, outer: str) -> bool:
            if outer.endswith("/"):
                return inner.startswith(outer)
            return inner == outer or inner.startswith(outer + "/")
        checks = (("SAME_FILE", files, lambda o: o == evidence),
                  ("INSIDE_OUTPUT_DIR", dirs, lambda o: at_or_under(evidence, o)),
                  ("ANCESTOR_OF_FILE", files, lambda o: at_or_under(o, evidence)),
                  ("ANCESTOR_OF_DIR", dirs, lambda o: at_or_under(o, evidence)),
                  ("INPUT_PART_NAME", inputs,
                   lambda o: len(o) >= 2 and re.fullmatch(re.escape(o[:-2]) + "[0-9][0-9]", evidence) is not None))
        for name, paths, hit in checks:
            for index, other in enumerate(paths):
                if other and hit(other):
                    return name, index
        return "ADMITTED", -1

    @staticmethod
    def _dest_generated(seed: int = 1102, count: int = 20000) -> list[tuple[str, list[str], list[str], list[str]]]:
        import random
        rng = random.Random(seed)
        segs = ("a", "ab", "a0", "new", "news", "stills", "a.m", "a.m00", "a.m0", "x9", "a.mx", "e.jsonl")

        def path() -> str:
            return "c:/" + "/".join(rng.choice(segs) for _ in range(rng.randrange(1, 5)))

        def variant(base: str) -> str:
            pick = rng.randrange(7)
            parts = base.split("/")
            if pick == 1 and len(parts) > 2:
                return "/".join(parts[:rng.randrange(2, len(parts))])   # a folder on its way
            if pick == 2:
                return base + "/" + rng.choice(segs)                       # below it
            if pick == 3:
                return base[:-2] + f"{rng.randrange(100):02d}"             # a loader part name
            if pick == 4:
                return base[:-2] + rng.choice(("0x", "x0", "9", "000"))    # near misses of a part name
            if pick == 5:
                return base + rng.choice(("s", "0", "00"))                 # a name that only starts with it
            if pick == 6:
                return path()
            return base
        cases = []
        for _ in range(count):
            pool = [path() for _ in range(3)]

            def some(n: int) -> list[str]:
                return [rng.choice(pool + [""]) if rng.random() < 0.8 else path() for _ in range(rng.randrange(n + 1))]
            files, dirs, inputs = some(4), some(3), some(2)
            evidence = "c:/" if rng.random() < 0.01 else variant(rng.choice(pool))
            cases.append((evidence, files, dirs, inputs))
        return cases

    def _dest_run(self, cases, *args: str) -> list[tuple[str, int]]:
        import shutil
        compiler = shutil.which("g++") or shutil.which("c++") or shutil.which("clang++")
        if not compiler:
            self.skipTest("SKIP no C++ compiler on PATH")
        source = ROOT / "tests" / "console" / "preview_evidence_destination_oracle.cpp"
        text = "".join("\t".join((e, "|".join(f), "|".join(d), "|".join(i))) + "\n" for e, f, d, i in cases)
        with tempfile.TemporaryDirectory() as tmp:
            exe = str(Path(tmp) / "preview_evidence_destination_oracle.exe")
            build = subprocess.run([compiler, "-std=c++17", "-O0", "-o", exe, str(source)],
                                   capture_output=True, text=True, timeout=300)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([exe, *args], input=text, capture_output=True, text=True, timeout=120)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        lines = run.stdout.splitlines()
        self.assertEqual(lines[-1], f"CASES {len(cases)}")
        return [(line.split()[1], int(line.split()[2])) for line in lines if line.startswith("VERDICT ")]

    def test_r18_57fe0914_a4_the_adversary_inputs_are_refused_and_near_misses_admitted(self):
        cases = [row[:4] for row in self._DEST_ROWS]
        expected = [row[4:] for row in self._DEST_ROWS]
        self.assertEqual([self._dest_oracle(*case) for case in cases], expected)   # the oracle reads the rows as written
        self.assertEqual(self._dest_run(cases), expected)

    def test_r18_57fe0914_a4_every_generated_case_matches_the_exact_oracle(self):
        cases = self._dest_generated()
        got = self._dest_run(cases)
        want = [self._dest_oracle(*case) for case in cases]
        bad = [(case, g, w) for case, g, w in zip(cases, got, want) if g != w]
        self.assertEqual(bad[:5], [], f"{len(bad)} of {len(cases)} verdicts differ from the oracle")
        for kind in self._DEST_KINDS + ("ADMITTED",):
            self.assertGreaterEqual(sum(1 for v, _ in want if v == kind), 100, kind)   # every verdict is exercised

    def test_r18_57fe0914_a4_the_rule_before_r18_admitted_both_adversary_inputs(self):
        cases = [row[:4] for row in self._DEST_ROWS[:2]]
        self.assertEqual(self._dest_run(cases, "--old"), [("ADMITTED", -1), ("ADMITTED", -1)])
        generated = self._dest_generated(count=4000)
        old = self._dest_run(generated, "--old")
        missed = sum(1 for case, v in zip(generated, old)
                     if v[0] == "ADMITTED" and self._dest_oracle(*case)[0] != "ADMITTED")
        self.assertGreater(missed, 100)   # the sweep tells the two rules apart

    def test_r18_57fe0914_a4_the_session_applies_the_rule_before_it_reserves(self):
        session = _function_body(self.MAIN, "bool MainWindow::openPreviewEvidenceSession(")
        rule = session.index("preview_evidence::destinationRefusal(")
        self.assertLess(rule, session.index("preview_evidence::global().open( options.previewEvidencePath"))
        self.assertLess(rule, session.index("preview_evidence::clipTokenForFile("))
        self.assertIn("const QStringList clipInputs = { options.inputPath, options.stressSwitchInputPath };", session)
        self.assertIn("evidenceKey.toStdString(), fileKeys, keys( outputDirs, key ), keys( clipInputs, loaderKey ) );",
                      session)
        self.assertIn("out.push_back( path.isEmpty() ? std::string() : keyOf( path ).toStdString() );", session)
        self.assertIn("std::vector<std::string> fileKeys = keys( sameFile, key );", session)
        self.assertIn("perfFieldLogEnabled() ? perfFieldLogPath() : QString() };", session)   # the sibling output
        self.assertNotIn("( evidenceKey + QLatin1Char( '/' ) ).startsWith(", session)   # the rule lives in the header
        for kind in ("SameFile", "InsideOutputDir", "AncestorOfFile", "AncestorOfDir", "InputPartName"):
            self.assertIn(f"case preview_evidence::DestinationVerdict::{kind}:", session[rule:], kind)
        self.assertIn('#include "PreviewEvidenceDestination.h"', self.MAIN)
        pro = (ROOT / "platform" / "qt" / "MLVApp.pro").read_text(encoding="utf-8")
        self.assertIn("PreviewEvidenceDestination.h", pro)

    def test_r18_57fe0914_a4_the_runner_refuses_evidence_at_a_folder_on_the_way_to_its_outputs(self):
        with tempfile.TemporaryDirectory() as t:
            out = Path(t) / "new" / "result.json"
            folder = self._runner_guard(str(out), str(Path(t) / "new"))
            prefix = self._runner_guard(str(out), str(Path(t) / "ne"))
            trace = self._runner_guard(str(Path(t) / "result.json"), str(Path(t) / "tr"),
                                       trace=str(Path(t) / "tr" / "trace.jsonl"))
        for got in (folder, trace):
            self.assertTrue(got.startswith("REFUSED PREVIEW_EVIDENCE_OUTPUT_PATH_SHARED"), got)
        self.assertEqual(prefix, "ADMITTED")

    # r18 pass 1 (adversary bbb82791 A2, A3): the keys. A path is resolved through its LONGEST EXISTING PREFIX (an alias
    # folder on the way of a missing tail is still the same place), and a clip input is keyed as the loader names its
    # parts: its folder resolved, its own name as written (a linked input's parts sit beside the link, not the target).
    # The driver's --resolve mode runs preview_evidence::destinationResolvedPath / destinationLoaderPath over a fake
    # file system (path=real pairs; a path exists iff it is listed) and _dest_resolve_oracle is the exact oracle.
    @staticmethod
    def _dest_resolve_oracle(absolute: str, fs: dict[str, str]) -> tuple[str, str]:
        def resolved(p: str) -> str:
            parts = p.split("/")
            for cut in range(len(parts), 0, -1):
                head = "/".join(parts[:cut])
                head = head + "/" if head.endswith(":") else head
                if head in fs:
                    rest = parts[cut:]
                    return fs[head] if not rest else fs[head].rstrip("/") + "/" + "/".join(rest)
            return p
        folder, name = absolute.rsplit("/", 1)
        folder = folder + "/" if folder.endswith(":") else folder
        return resolved(absolute), resolved(folder).rstrip("/") + "/" + name

    @staticmethod
    def _dest_fake_fs(rng) -> dict[str, str]:
        fs = {"c:/": "c:/"}
        real = ["c:/r", "c:/r/a", "c:/r/a/b", "c:/r/new", "c:/q", "c:/q/x"]
        real = [p for p in real if rng.random() < 0.8 or p.count("/") == 1]
        for p in real:
            if p.rsplit("/", 1)[0] in fs or p.count("/") == 1:
                fs[p] = p
        for alias, target in (("c:/al", "c:/r"), ("c:/r/ln", "c:/q"), ("c:/q/x/up", "c:/r/a")):
            if target in fs and alias.rsplit("/", 1)[0] in fs and rng.random() < 0.7:
                for p in [k for k in fs if k == target or k.startswith(target + "/")]:
                    fs[alias + p[len(target):]] = fs[p]
        return fs

    def _dest_resolve_run(self, rows, *mode: str) -> list[str]:
        import shutil
        compiler = shutil.which("g++") or shutil.which("c++") or shutil.which("clang++")
        if not compiler:
            self.skipTest("SKIP no C++ compiler on PATH")
        source = ROOT / "tests" / "console" / "preview_evidence_destination_oracle.cpp"
        text = "".join("\t".join(row) + "\n" for row in rows)
        with tempfile.TemporaryDirectory() as tmp:
            exe = str(Path(tmp) / "preview_evidence_destination_oracle.exe")
            build = subprocess.run([compiler, "-std=c++17", "-O0", "-o", exe, str(source)],
                                   capture_output=True, text=True, timeout=300)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([exe, *mode], input=text, capture_output=True, text=True, timeout=120)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        return [line for line in run.stdout.splitlines() if not line.startswith("CASES ")]

    def test_r18_bbb82791_a2_a3_every_resolved_key_matches_the_exact_oracle(self):
        import random
        rng = random.Random(1102)
        segs = ("r", "a", "b", "new", "al", "ln", "up", "q", "x", "missing", "stills")
        rows, want = [], []
        for _ in range(6000):
            fs = self._dest_fake_fs(rng)
            base = rng.choice([k for k in fs if k != "c:/"] + ["c:"])   # an existing path (alias or real), or the root
            absolute = "/".join([base] + [rng.choice(segs) for _ in range(rng.randrange(0 if base != "c:" else 1, 3))])
            rows.append((absolute, "|".join(f"{k}={v}" for k, v in fs.items())))
            want.append("RESOLVED " + "\t".join(self._dest_resolve_oracle(absolute, fs)))
        got = self._dest_resolve_run(rows, "--resolve")
        bad = [(row[0], g, w) for row, g, w in zip(rows, got, want) if g != w]
        self.assertEqual(bad[:5], [], f"{len(bad)} of {len(rows)} keys differ from the oracle")
        self.assertGreater(sum(1 for (a, _), w in zip(rows, want) if w.split()[1] != a), 1000)   # aliases resolved

    # each scenario: evidence, files, dirs, inputs (all as given) and the fake file system; the driver keys them the
    # way MainWindow does (--case-fs) or the way bbb82791 did (--old-keys: canonical if it exists, else the canonical
    # parent plus the name, else as written; the input by its canonical self)
    _DEST_FS_SCENARIOS = (
        # A2: the contact-sheet directory reached through an alias, below a folder that does not exist yet
        (("c:/review/real/new", "", "c:/review/alias/new/stills", "",
          "c:/=c:/|c:/review=c:/review|c:/review/real=c:/review/real|c:/review/alias=c:/review/real"),
         "VERDICT ANCESTOR_OF_DIR 0"),
        # A3: a linked input; the loader opens its parts beside the link, under the name as written
        (("c:/w/tests/fixtures/clips/inputs/scene.m00", "", "", "c:/w/tests/fixtures/clips/inputs/scene.mlv",
          "c:/=c:/|c:/w=c:/w|c:/w/tests=c:/w/tests|c:/w/tests/fixtures=c:/w/tests/fixtures"
          "|c:/w/tests/fixtures/clips=c:/w/tests/fixtures/clips"
          "|c:/w/tests/fixtures/clips/inputs=c:/w/tests/fixtures/clips/inputs"
          "|c:/w/tests/fixtures/clips/library=c:/w/tests/fixtures/clips/library"
          "|c:/w/tests/fixtures/clips/inputs/scene.mlv=c:/w/tests/fixtures/clips/library/original.mlv"),
         "VERDICT INPUT_PART_NAME 0"),
    )

    def test_r18_bbb82791_a2_a3_an_alias_ancestor_and_a_linked_inputs_part_are_refused(self):
        rows = [scenario for scenario, _ in self._DEST_FS_SCENARIOS]
        self.assertEqual(self._dest_resolve_run(rows, "--case-fs"), [want for _, want in self._DEST_FS_SCENARIOS])
        # the keys as bbb82791 made them admit both
        self.assertEqual(self._dest_resolve_run(rows, "--old-keys"), ["VERDICT ADMITTED -1"] * len(rows))

    def test_r18_bbb82791_a2_a3_the_session_keys_through_the_header(self):
        session = _function_body(self.MAIN, "bool MainWindow::openPreviewEvidenceSession(")
        self.assertIn("preview_evidence::destinationResolvedPath(", session)
        self.assertIn("preview_evidence::destinationLoaderPath(", session)
        self.assertIn("QFileInfo( QString::fromStdString( path ) ).canonicalFilePath().toStdString();", session)
        self.assertIn("preview_evidence::destinationLoaderPath( absoluteOf( path ), canonicalOf )", session)
        self.assertIn("for( const std::string &sidecar : keys( sidecars, loaderKey ) ) fileKeys.push_back( sidecar );",
                      session)
        self.assertIn("fileKeys, keys( outputDirs, key ), keys( clipInputs, loaderKey ) );", session)

    # r18 pass 1 (adversary bbb82791 A4): the env-gated diagnostic dumps are output directories of the run too, and so
    # is the loader's .MAPP sidecar of each clip input (src/mlv/video_mlv.c load_mapp/save_mapp: the name from its last
    # '.' replaced by .MAPP), which the loader reads and may write. They are refused like every other output.
    def test_r18_bbb82791_a4_diagnostic_dumps_and_the_mapp_sidecar_are_outputs(self):
        session = _function_body(self.MAIN, "bool MainWindow::openPreviewEvidenceSession(")
        rule = session.index("preview_evidence::destinationRefusal(")
        for env in ("MLVAPP_WINDOW_READBACK_DIR", "MLVAPP_FRAME_GRAB_DIR", "MLVAPP_PLAYBACK_WARM_REUSE_MISS_DUMP_DIR",
                    "MLVAPP_GPU_PLAYBACK_RECON_DUMP_LIVE_VECTOR_DIR"):
            self.assertIn(f'"{env}"', session[session.index("diagnosticNames[] = {"):rule], env)   # r20: by name
        self.assertIn("preview_evidence::destinationMappSidecar(", session[:rule])
        rows = [("c:/w/tests/fixtures/clips/a.mlv",), ("c:/w/tests/fixtures/clips/x.y/a.mlv",), ("c:/d.x/noext",),
                ("c:/w/tests/fixtures/clips/a.b.mlv",)]
        want = ["MAPP " + (p[:p.rfind(".")] + ".MAPP") for (p,) in rows]
        self.assertEqual(self._dest_resolve_run(rows, "--mapp"), want)
        loader = (ROOT / "src" / "mlv" / "video_mlv.c").read_text(encoding="utf-8", errors="replace")
        self.assertIn("char * dot = strrchr(mapp_filename, '.');", loader)
        self.assertIn('memcpy(dot, ".MAPP\\0", 6);', loader)

    # r20 (adversary 806ed385 A4): each diagnostic dump is keyed as its writer reads it. The readback, frame-grab and
    # live-vector writers take the variable untrimmed (GpuDisplayWindow.cpp, GpuDisplayViewport.cpp, MainWindow.cpp,
    # llrawproc.c, dualiso.c) and the warm-miss dump trims it, so both spellings are output directories. A2 class sibling:
    # on Windows every key drops each component's trailing dots and spaces, as Win32 does when it opens the path.
    def test_r20_806ed385_a4_diagnostic_dirs_are_keyed_as_their_writers_read_them(self):
        session = _function_body(self.MAIN, "bool MainWindow::openPreviewEvidenceSession(")
        rule = session.index("preview_evidence::destinationRefusal(")
        ahead = session[:rule]
        self.assertNotIn("qEnvironmentVariable( name ).trimmed(); };", ahead)
        self.assertIn("const QString raw = qEnvironmentVariable( name );", ahead)
        self.assertIn("return raw.trimmed() == raw ? QStringList{ raw } : QStringList{ raw, raw.trimmed() };", ahead)
        for env in ("MLVAPP_WINDOW_READBACK_DIR", "MLVAPP_FRAME_GRAB_DIR", "MLVAPP_PLAYBACK_WARM_REUSE_MISS_DUMP_DIR",
                    "MLVAPP_GPU_PLAYBACK_RECON_DUMP_LIVE_VECTOR_DIR"):
            self.assertIn(f'"{env}"', ahead, env)
        self.assertIn("for( const char *name : diagnosticNames ) outputDirs << diagnosticDirs( name );", ahead)
        self.assertIn("preview_evidence::destinationWin32Fold(", ahead)
        # the writers this rule is keyed for still read the variable as the comment says
        window = (ROOT / "platform" / "qt" / "GpuDisplayWindow.cpp").read_text(encoding="utf-8", errors="replace")
        self.assertIn('static const QByteArray rbDir = qgetenv("MLVAPP_WINDOW_READBACK_DIR");', window)
        self.assertIn('QString::fromLocal8Bit( qgetenv( "MLVAPP_PLAYBACK_WARM_REUSE_MISS_DUMP_DIR" ) ).trimmed();', window)
        viewport = (ROOT / "platform" / "qt" / "GpuDisplayViewport.cpp").read_text(encoding="utf-8", errors="replace")
        self.assertIn('static const QByteArray dir = qgetenv("MLVAPP_FRAME_GRAB_DIR");', viewport)

    # r20 (806ed385 A2 class, the C++ side): the Win32 fold, against an exact oracle over generated components
    def test_r20_806ed385_win32_fold_matches_the_win32_component_rule(self):
        import random
        rng = random.Random(2020)
        atoms = ("c:", "scratch", "shots", "a.b", "x", ".", "..", " ", ". ", "shots.jsonl")
        tails = ("", ".", " ", "..", ". ", " .", "  ")
        rows, want = [], []
        for _ in range(4000):
            comps = [rng.choice(atoms) + rng.choice(tails) for _ in range(rng.randrange(1, 6))]
            path = "/".join(comps)
            rows.append((path,))
            # the oracle: each component with its trailing dots and spaces dropped, unless nothing would be left
            want.append("FOLD [" + "/".join(c.rstrip(". ") or c for c in path.split("/")) + "]")
        got = self._dest_resolve_run(rows, "--fold")
        bad = [(row[0], g, w) for row, g, w in zip(rows, got, want) if g != w]
        self.assertEqual(bad[:5], [], f"{len(bad)} of {len(rows)} folds differ from the oracle")
        self.assertEqual(self._dest_resolve_run([("c:/scratch/ shots.jsonl ",), ("c:/scratch/shots.",)], "--fold"),
                         ["FOLD [c:/scratch/ shots.jsonl]", "FOLD [c:/scratch/shots]"])

    # r18 pass 1 (adversary bbb82791 A6): the final rename of the held temporary file can fail with the name still vacant
    # (ERROR_ACCESS_DENIED after the reservation was moved aside). Only a file now under the name is a replacement; any
    # other failure puts the empty reservation back under its own name and reports a write failure, so the destination
    # is never left absent and the code is not RESERVATION_REPLACED.
    def test_r18_bbb82791_a6_a_failed_publish_on_a_vacant_name_restores_the_reservation(self):
        writer = (ROOT / "platform" / "qt" / "PreviewPresentationEvidence.cpp").read_text(encoding="utf-8")
        end = _function_body(writer, "bool Writer::end(")
        publish = end.index("const bool published = renameHeld(tmp, nameW);")
        branch = end[publish:end.index("CloseHandle(tmp);\n        return m_error.isEmpty();", publish)]
        why = branch.index("const DWORD why = GetLastError();")
        self.assertIn("const bool taken = why == ERROR_ALREADY_EXISTS || why == ERROR_FILE_EXISTS;", branch)
        restore = branch.index("if ( taken || !renameHeld(held, nameW) ) discardHeld(held);")
        self.assertLess(why, restore)
        self.assertIn('m_error = taken ? QStringLiteral("PREVIEW_EVIDENCE_RESERVATION_REPLACED")', branch)
        self.assertIn(': QStringLiteral("PREVIEW_EVIDENCE_WRITE_FAILED");', branch)
        self.assertLess(branch.index("if ( !published )"), branch.index("discardHeld(held);   // the moved-off reservation"))

    def test_a5_loaded_block_token_equals_the_producers_token(self):
        exe = os.environ.get(FIXTURE_ENV)
        if not exe or not Path(exe).is_file():
            self.skipTest(f"SKIP no preview_evidence_fixture: set {FIXTURE_ENV}")
        with tempfile.TemporaryDirectory() as t:
            clip = Path(t) / "a.bin"
            clip.write_bytes(CLIP_A_BYTES)
            out = subprocess.run([exe, "--token-of", str(clip)], check=True, capture_output=True, text=True,
                                 timeout=60).stdout.split()
        self.assertEqual(out, [A, A])


class PublishTests(unittest.TestCase):
    """r2 continuation (adversary 88dd8c7e A19): the writer's real end() / abandon() through the fixture."""

    def publish(self, mode: str) -> tuple[str, list[tuple[str, int]]]:
        exe = os.environ.get(FIXTURE_ENV)
        if not exe or not Path(exe).is_file():
            self.skipTest(f"SKIP no preview_evidence_fixture: set {FIXTURE_ENV}")
        with tempfile.TemporaryDirectory() as t:
            out = subprocess.run([exe, "--publish-check", t, mode], check=True, capture_output=True, text=True,
                                 timeout=60).stdout.strip()
            return out, sorted((p.name, p.stat().st_size) for p in Path(t).iterdir())

    def test_a_whole_session_is_published_under_the_final_name(self):
        out, files = self.publish("whole")
        self.assertEqual(out, "ok=1 error=")
        self.assertEqual([n for n, _ in files], ["s.jsonl"])
        self.assertGreater(files[0][1], 0)

    def test_a_short_write_leaves_only_the_empty_reservation(self):
        out, files = self.publish("short-write")
        self.assertEqual(out, "ok=0 error=PREVIEW_EVIDENCE_WRITE_FAILED")
        self.assertEqual(files, [("s.jsonl", 0)])   # no prefix under the final name, no temporary file left

    def test_a_path_replaced_before_publication_is_never_overwritten(self):   # e5edc7ad A19
        out, files = self.publish("replaced")
        self.assertEqual(out, "ok=0 error=PREVIEW_EVIDENCE_RESERVATION_REPLACED")
        self.assertEqual(files, [("s.jsonl", len(b"other-writer\n"))])   # the other writer's file, untouched

    # r6 (adversary 8b07f68d A6): an other writer in the instant after the ownership check, or after the reservation
    # left the name, never loses its file: either its replacement could not land (the session is published whole), or
    # it landed and the session is refused with that file untouched. Never both a landed replacement and ok=1.
    def _assert_publication_replaces_only_its_reservation(self, mode: str) -> None:
        exe = os.environ.get(FIXTURE_ENV)
        if not exe or not Path(exe).is_file():
            self.skipTest(f"SKIP no preview_evidence_fixture: set {FIXTURE_ENV}")
        with tempfile.TemporaryDirectory() as t:
            out = subprocess.run([exe, "--publish-check", t, mode], check=True, capture_output=True, text=True,
                                 timeout=60).stdout.strip()
            names = sorted(p.name for p in Path(t).iterdir())
            final = (Path(t) / "s.jsonl").read_bytes() if (Path(t) / "s.jsonl").exists() else None
        self.assertEqual(names, ["s.jsonl"], out)   # no temporary file or moved reservation left behind
        if out.startswith("other_wrote=1 "):
            self.assertEqual(out, "other_wrote=1 ok=0 error=PREVIEW_EVIDENCE_RESERVATION_REPLACED")
            self.assertEqual(final, b"other-writer\n")
        else:
            self.assertEqual(out, "other_wrote=0 ok=1 error=")
            self.assertTrue(final.startswith(b'{"'), final[:40])

    def test_r6_a6_a_replacement_after_the_ownership_check_is_never_overwritten(self):
        self._assert_publication_replaces_only_its_reservation("replaced-after-check")

    def test_r6_a6_a_file_put_at_the_name_while_the_reservation_is_moved_off_is_never_overwritten(self):
        self._assert_publication_replaces_only_its_reservation("replaced-in-gap")

    # r17 (adversary 3f565770 A4): the same rule read off the source, so it holds where no fixture is built. The temporary
    # file was a QFile closed after its last byte and then moved by name (MoveFileExW), which left it open to a swap. It is
    # now one handle with no sharing from creation (CREATE_NEW) through the write, the flush and the rename onto the name,
    # and it is closed only after publication. 57fe0914 A16 (C++ sibling): no side name is the destination plus a suffix.
    def test_r17_a4_the_temporary_file_is_held_unshared_from_creation_to_publication(self):
        src = (ROOT / "platform" / "qt" / "PreviewPresentationEvidence.cpp").read_text(encoding="utf-8")
        end = _function_body(src, "bool Writer::end(")
        win = end[end.index("#ifdef Q_OS_WIN"):end.index("#else")]
        create = win.index("const HANDLE tmp = CreateFileW(wide(tmpPath).c_str(), GENERIC_WRITE | DELETE, 0, nullptr, "
                           "CREATE_NEW,")
        write = win.index("WriteFile(tmp, out.constData(),")
        flush = win.index("FlushFileBuffers(tmp)")
        check = win.index("handleIdentity(info) == m_reservationIdentity")
        publish = win.index("const bool published = renameHeld(tmp, nameW);")
        close = win.index("CloseHandle(tmp);")
        self.assertLess(create, write)
        self.assertLess(write, flush)
        self.assertLess(flush, check)
        self.assertLess(check, publish)
        self.assertLess(publish, close)
        self.assertEqual(win.count("CloseHandle(tmp);"), 1)
        self.assertIn("info->ReplaceIfExists = FALSE;", win)
        for gone in ("MoveFileExW(", "QFile tmp(", "QFile::remove(tmpPath)", "path + QStringLiteral("):
            self.assertNotIn(gone, win)
        self.assertIn('QStringLiteral(".pe-%1.publish")', win)
        self.assertIn('QStringLiteral(".pe-%1.reserved")', win)

    # r17 (adversary 3f565770 A4): another writer swaps the session's temporary file for "{}\n" after its last byte and
    # before publication. Either the swap cannot land (the temporary file is held with no sharing) and the session is
    # published whole, or it lands and nothing is published as a success. Never "{}" under the name with ok=1.
    def test_r17_a4_a_swapped_temporary_file_is_never_published_as_success(self):
        exe = os.environ.get(FIXTURE_ENV)
        if not exe or not Path(exe).is_file():
            self.skipTest(f"SKIP no preview_evidence_fixture: set {FIXTURE_ENV}")
        with tempfile.TemporaryDirectory() as t:
            out = subprocess.run([exe, "--publish-check", t, "staging-replaced-in-gap"], check=True,
                                 capture_output=True, text=True, timeout=60).stdout.strip()
            final = (Path(t) / "s.jsonl").read_bytes() if (Path(t) / "s.jsonl").exists() else None
        if out.endswith("ok=1 error="):
            self.assertEqual(out, "staging_swapped=0 ok=1 error=")
            self.assertTrue(final.startswith(b'{"'), final[:40])
        else:
            self.assertNotEqual(final, b"{}\n", out)

    def test_an_abandoned_session_leaves_the_empty_reservation_with_its_reason(self):
        out, files = self.publish("abandon")
        self.assertEqual(out, "ok=0 error=PREVIEW_EVIDENCE_SOURCE_CHANGED (fixture)")
        self.assertEqual(files, [("s.jsonl", 0)])


class FixtureDriftTests(unittest.TestCase):
    def test_fixture_regenerates_the_committed_sessions(self):
        exe = os.environ.get(FIXTURE_ENV)
        if not exe or not Path(exe).is_file():
            self.skipTest(f"SKIP no preview_evidence_fixture: set {FIXTURE_ENV} to a build of "
                          "tests/console/preview_evidence_fixture.pro")
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            for scenario in ["good"] + sorted(SCENARIOS):
                run_fixture(exe, tmp / scenario, scenario)
                want = sorted(p.name for p in (GOLDEN / scenario).glob("*.jsonl"))
                got = sorted(p.name for p in (tmp / scenario).glob("*.jsonl"))
                self.assertEqual(got, want, scenario)
                for name in want:
                    # the writer writes LF; a core.autocrlf checkout may hold CRLF, which is not a writer change
                    committed = (GOLDEN / scenario / name).read_bytes().replace(b"\r\n", b"\n")
                    self.assertEqual((tmp / scenario / name).read_bytes(), committed,
                                     f"{scenario}/{name} differs from the writer's output: regenerate")


def regenerate() -> int:
    exe = os.environ.get(FIXTURE_ENV)
    if not exe or not Path(exe).is_file():
        print(f"set {FIXTURE_ENV} to a built preview_evidence_fixture", file=sys.stderr)
        return 2
    # r2 (adversary A21 on 58c1e858): every scenario is generated into a scratch directory first; the committed set is
    # replaced only after all of them were written, so a failing fixture leaves it untouched
    with tempfile.TemporaryDirectory() as t:
        scratch = Path(t)
        for scenario in ["good"] + sorted(SCENARIOS):
            run_fixture(exe, scratch / scenario, scenario)
        for scenario in ["good"] + sorted(SCENARIOS):
            target = GOLDEN / scenario
            target.mkdir(parents=True, exist_ok=True)
            for old in target.glob("*.jsonl"):
                old.unlink()
            for new in (scratch / scenario).glob("*.jsonl"):
                (target / new.name).write_bytes(new.read_bytes())
    return 0


if __name__ == "__main__":
    if "--regenerate" in sys.argv:
        sys.exit(regenerate())
    unittest.main()
