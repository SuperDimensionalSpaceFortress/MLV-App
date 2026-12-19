"""GPU-PREVIEW-MATRIX-PRODUCER-1: the preview matrix producer proves rows from presentations and refuses the rest.

Clip fixtures are synthetic MLV *headers* (MLVI + RAWI + RAWC + an empty VIDF), written under a temporary directory
with a neutral extension; no footage is read or written. The content check runs against a fixture-scoped table, the
same way tools/repo_hygiene/test_verify_consented_footage.py exercises it.
"""
from __future__ import annotations

import copy
import hashlib
import json
import os
import re
import struct
import tempfile
import unittest
from pathlib import Path

from tools.repo_hygiene import gpu_preview_matrix as gpm

ROOT = Path(__file__).resolve().parents[2]
SOURCE = "9e08bee9a7bdd256974464e5ca98c40ac58872f6"
EXE = "a" * 64
DLL = "b" * 64
BINDING = {"source": SOURCE, "host": "bachelor", "exe": EXE, "dll": DLL}


# ------------------------------------------------------------------ the deployed scanner contract, verbatim
# Copied from the pinned scanner (gpu-evidence versions/a808d558aaf43f9acacebe886e51c46abe794b27,
# tools/factory/gpu_evidence.py, check_preview). The producer's rows must satisfy it unchanged.
HEX = re.compile('[0-9a-f]{64}')


def require(ok, message):
    if not ok:
        raise ValueError(message)


def check_preview(rows, baseline):
    cases = {(s, mode) for s in (1, 2, 4, 8)
             for mode in ('cold', 'warm', 'seek', 'pause', 'aba', 'no-readback')}
    require(len(rows) == len(cases) and {(r['scale'], r['mode']) for r in rows} == cases, 'preview coverage')
    for r in rows:
        pin = baseline[str(r['scale'])][r['mode']]
        cuda = pin['backend'] == 'cuda'
        clamped = cuda and r['actual_scale'] != r['scale']
        if clamped:
            require(r['actual_scale'] == 1 and (r['scale'] == 8 or r['mode'] in ('seek', 'pause'))
                    and pin.get('reason') == 'DECLARED_CLAMP'
                    and r.get('reason') == pin['reason'], 'unexpected scale clamp')
        if r['mode'] == 'no-readback' and r['scale'] == 8:
            require(clamped, '8x texture route must be clamped')
        require(pin['backend'] in ('cuda', 'cpu-fallback') and
                (cuda or (r['mode'] != 'no-readback' and r['reason'] == pin['reason'] != '')) and
                r['frames'] == len(r['trace']) >= (3 if r['mode'] == 'aba' else 1) and
                r['cuda_frames'] == r['frames'] * cuda and r['trace'] == pin['trace'] and
                r['actual_scale'] == pin['actual_scale'] and
                r['display_hash'] == pin['display_hash'] != '0'*64 and HEX.fullmatch(r['display_hash']) and
                pin['rawc_height'] == r['display_height'] > 1 and
                pin['rawc_width'] == r['display_width'] > 1 and
                (r['mode'] != 'no-readback' or r['readbacks'] == 0), 'presentation regression')
        if r['mode'] == 'aba':
            a, b, c = r['trace'][:3]
            require(a == c and a != b, 'clip reuse')


# ------------------------------------------------------------------ fixtures

def header_bytes(width, height, bx, sx, by, sy, guid):
    mlvi = bytearray(52)
    mlvi[0:4] = b"MLVI"
    struct.pack_into("<I", mlvi, 4, 52)
    mlvi[8:16] = b"v2.0\0\0\0\0"
    struct.pack_into("<Q", mlvi, 16, guid)
    rawi = bytearray(180)
    rawi[0:4] = b"RAWI"
    struct.pack_into("<I", rawi, 4, 180)
    struct.pack_into("<HH", rawi, 16, width, height)
    rawc = bytearray(32)
    rawc[0:4] = b"RAWC"
    struct.pack_into("<I", rawc, 4, 32)
    struct.pack_into("<BBBB", rawc, 24, bx, sx, by, sy)
    vidf = bytearray(32)
    vidf[0:4] = b"VIDF"
    struct.pack_into("<I", vidf, 4, 32)
    return bytes(mlvi + rawi + rawc + vidf)


def clip_from(data, clip_id, slot):
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "c.bin"
        path.write_bytes(data)
        info = gpm.read_clip_header(path)
    return dict(info, clip_id=clip_id, slot=slot)


CLIP_A_BYTES = header_bytes(1920, 1080, 1, 0, 1, 0, 0x1243)
CLIP_B_BYTES = header_bytes(1736, 976, 3, 0, 1, 4, 0x1456)   # sampling 3x5: aspect 5/3, displayed 1736x1627
CLIPS = {"A": clip_from(CLIP_A_BYTES, "M16-1243", "A"), "B": clip_from(CLIP_B_BYTES, "M16-1456", "B")}
A, B = CLIPS["A"]["token"], CLIPS["B"]["token"]
FOOTAGE_TABLE = {"clips": {
    "M16-1243": ((len(CLIP_A_BYTES), hashlib.sha256(CLIP_A_BYTES).hexdigest(), ""),),
    "M16-1456": ((len(CLIP_B_BYTES), hashlib.sha256(CLIP_B_BYTES).hexdigest(), ""),),
}}


def pixels(clip, frame, actual):
    return hashlib.sha256(f"{clip}:{frame}:{actual}".encode()).hexdigest()


class Session:
    def __init__(self, scale, pid, name):
        self.name, self.scale = name, scale
        self.head = {"schema": gpm.SCHEMA, "kind": "session", "source": SOURCE, "exe_sha256": EXE,
                     "dll_sha256": DLL, "host": "bachelor", "pid": pid, "requested_scale": scale, "loop": False,
                     "clips": {"A": A, "B": B}}
        self.events, self.seq, self.serial, self.processing, self.capture = [], 0, 0, 0, 0

    def add(self, **ev):
        self.seq += 1
        ev["seq"] = self.seq
        self.events.append(ev)
        return ev

    def open(self, token):
        return self.add(kind="clip_open", token=token)

    def phase(self, name):
        return self.add(kind="phase", phase=name, processing_readbacks=self.processing,
                        capture_readbacks=self.capture)

    def present(self, clip, frame, actual=None, backend="cuda", reason=None, route=None,
                basis="presented_video_pixels"):
        actual = self.scale if actual is None else actual
        if reason is None:
            reason = gpm.DECLARED_CLAMP if actual != self.scale else ""
        if route is None:
            # the runtime declares a clamp only on the texture route (PreviewPresentationEvidence.cpp:416)
            route = gpm.NO_READBACK_ROUTE if actual != self.scale else "readback"
        self.serial += 1
        if route != gpm.NO_READBACK_ROUTE:
            self.processing += 1
        info = CLIPS["A"] if clip == A else CLIPS["B"]
        return self.add(kind="present", serial=self.serial, painted_serial=self.serial, clip=clip, frame=frame,
                        requested_scale=self.scale, actual_scale=actual, backend=backend, reason=reason,
                        route=route, digest={"basis": basis, "sha256": pixels(clip, frame, actual),
                                             "width": info["display_width"], "height": info["display_height"]})

    def seek(self, target):
        return self.add(kind="seek", target_frame=target, request_serial=self.serial)

    def pause(self, frame):
        return self.add(kind="pause", frame=frame)

    def end(self):
        return self.add(kind="end", processing_readbacks=self.processing, capture_readbacks=self.capture)

    def text(self):
        return "\n".join(json.dumps(e) for e in [self.head] + self.events) + "\n"

    def parsed(self):
        return {"name": self.name, "sha256": hashlib.sha256(self.text().encode()).hexdigest(),
                "head": copy.deepcopy(self.head), "events": copy.deepcopy(self.events)}


def good_world():
    sessions = []
    for s in gpm.SCALES:
        full = 1 if s == 8 else s           # the CUDA texture route clamps 8x to 1x
        still = 1                           # paused / sought texture frames resolve to 1x
        m = Session(s, 100 + s, f"main-s{s}.jsonl")
        m.open(A)
        m.phase("cold")
        for f in (10, 11, 12):
            m.present(A, f, full)
        m.phase("warm")
        for f in (10, 11, 12):
            m.present(A, f, full)
        m.phase("seek")
        m.seek(40)
        m.present(A, 40, still)
        m.seek(5)
        m.present(A, 5, still)
        m.phase("pause")
        m.present(A, 20, full)
        m.present(A, 21, full)
        m.pause(21)
        m.present(A, 21, still)
        m.phase("aba")
        m.present(A, 10, full)
        m.open(B)
        m.present(B, 10, full)
        m.open(A)
        m.present(A, 10, full)
        m.end()
        n = Session(s, 200 + s, f"noreadback-s{s}.jsonl")
        n.open(A)
        n.phase("no-readback")
        for f in (30, 31, 32):
            n.present(A, f, full, route=gpm.NO_READBACK_ROUTE, basis=gpm.NO_READBACK_BASIS)
        n.end()
        sessions += [m, n]
    return sessions


def assemble(sessions):
    return gpm.assemble([s.parsed() for s in sessions], BINDING, "bachelor", CLIPS)


def pin_from(rows):
    """What an independent reviewer would approve after looking at a reviewed capture (test-only stand-in)."""
    ref = {}
    for r in rows:
        ref.setdefault(str(r["scale"]), {})[r["mode"]] = {
            "backend": r["backend"], "trace": r["trace"], "actual_scale": r["actual_scale"],
            "display_hash": r["display_hash"], "rawc_width": r["display_width"], "rawc_height": r["display_height"],
            "reason": r["reason"]}
    return ref


def find(sessions, name):
    return next(s for s in sessions if s.name == name)


def presents(session, phase):
    out, cur = [], None
    for e in session.events:
        if e["kind"] == "phase":
            cur = e["phase"]
        elif e["kind"] == "present" and cur == phase:
            out.append(e)
    return out


def renumber(session):
    for i, e in enumerate(session.events):
        e["seq"] = i + 1


class DisplayDimensionTests(unittest.TestCase):
    def test_aspect_rule_matches_getMlvAspectRatio_and_stretch_policy(self):
        self.assertEqual(gpm.display_dims(1920, 1080, 0.0), (1920, 1080))
        self.assertEqual(gpm.display_dims(1920, 1080, 1.0), (1920, 1080))
        aspect = gpm.mlv_aspect_ratio({"binning_x": 3, "skipping_x": 0, "binning_y": 1, "skipping_y": 4})
        self.assertEqual(gpm.display_dims(1736, 976, aspect), (1736, 1627))   # lround(976 * 1.6667)
        aspect = gpm.mlv_aspect_ratio({"binning_x": 1, "skipping_x": 0, "binning_y": 3, "skipping_y": 0})
        self.assertEqual(gpm.display_dims(1280, 720, aspect), (1280, 2160))
        self.assertEqual(gpm.mlv_aspect_ratio(None), 0.0)

    def test_unrepresentable_aspect_and_tiny_frames_refuse(self):
        with self.assertRaises(gpm.Refusal) as ctx:
            gpm.display_dims(1920, 1080, 5.0)
        self.assertEqual(ctx.exception.code, "BAD_ASPECT")
        with self.assertRaises(gpm.Refusal):
            gpm.display_dims(1, 1080, 1.0)

    def test_clip_header_gives_a_pseudonymous_token_and_display_size(self):
        self.assertRegex(A, r"^[0-9a-f]{16}$")
        self.assertNotEqual(A, B)
        self.assertEqual((CLIPS["B"]["display_width"], CLIPS["B"]["display_height"]), (1736, 1627))
        self.assertEqual(clip_from(CLIP_A_BYTES, "M16-1243", "A")["token"], A)   # stable for the same clip
        self.assertNotIn("path", CLIPS["A"])
        with tempfile.TemporaryDirectory() as tmp:
            bad = Path(tmp) / "x.bin"
            bad.write_bytes(b"RIFF" + b"\0" * 60)
            with self.assertRaises(gpm.Refusal):
                gpm.read_clip_header(bad)


class GoodWorldTests(unittest.TestCase):
    def test_all_24_rows_are_proven_and_pass_the_deployed_scanner(self):
        rows, refusals = assemble(good_world())
        self.assertEqual(refusals, [])
        self.assertEqual(len(rows), 24)
        check_preview(rows, pin_from(rows))
        aba = next(r for r in rows if r["mode"] == "aba" and r["scale"] == 2)
        self.assertEqual(aba["trace"], [f"{A}:10", f"{B}:10", f"{A}:10"])
        self.assertEqual((aba["display_width"], aba["display_height"]), (1920, 1080))
        nr8 = next(r for r in rows if r["mode"] == "no-readback" and r["scale"] == 8)
        self.assertEqual((nr8["actual_scale"], nr8["reason"], nr8["readbacks"], nr8["capture_readbacks"]),
                         (1, gpm.DECLARED_CLAMP, 0, 0))
        cold = next(r for r in rows if r["mode"] == "cold" and r["scale"] == 4)
        self.assertEqual((cold["frames"], cold["cuda_frames"], cold["readbacks"]), (3, 3, 3))
        pause = next(r for r in rows if r["mode"] == "pause" and r["scale"] == 2)
        self.assertEqual((pause["trace"], pause["actual_scale"]), ([f"{A}:21"], 1))

    def test_a_changed_frame_fails_the_scanner_against_the_approved_pin(self):
        good, _ = assemble(good_world())
        world = good_world()
        m = find(world, "main-s2.jsonl")
        for p in presents(m, "cold") + presents(m, "warm"):
            if p["frame"] == 11:
                p["digest"]["sha256"] = hashlib.sha256(b"regressed").hexdigest()
        rows, refusals = assemble(world)
        self.assertEqual(refusals, [])
        with self.assertRaisesRegex(ValueError, "presentation regression"):
            check_preview(rows, pin_from(good))

    def test_a_cpu_fallback_control_with_its_reason_is_a_row(self):
        world = good_world()
        m = find(world, "main-s1.jsonl")
        for p in presents(m, "cold") + presents(m, "warm"):
            p["backend"], p["reason"], p["route"] = "cpu-fallback", "CUDA_UNAVAILABLE", "cpu"
        rows, refusals = assemble(world)
        self.assertEqual(refusals, [])
        cold = next(r for r in rows if r["mode"] == "cold" and r["scale"] == 1)
        self.assertEqual((cold["cuda_frames"], cold["reason"]), (0, "CUDA_UNAVAILABLE"))
        check_preview(rows, pin_from(rows))


class NegativeControlTests(unittest.TestCase):
    def refused(self, world, code, scale=None, mode=None):
        rows, refusals = assemble(world)
        hits = [r for r in refusals if r["code"] == code and (scale is None or r.get("scale") == scale)
                and (mode is None or r.get("mode") == mode)]
        self.assertTrue(hits, f"expected {code} for {mode} s{scale}, got {refusals}")
        if scale is not None:
            self.assertNotIn((scale, mode), {(r["scale"], r["mode"]) for r in rows})
        return rows, refusals

    # stale and cross-clip
    def test_stale_frame_after_seek(self):
        world = good_world()
        presents(find(world, "main-s2.jsonl"), "seek")[0]["frame"] = 12
        self.refused(world, "STALE_PRESENT", 2, "seek")

    def test_seek_present_older_than_its_request(self):
        world = good_world()
        m = find(world, "main-s2.jsonl")
        seek = next(e for e in m.events if e["kind"] == "seek")
        seek["request_serial"] = presents(m, "seek")[0]["serial"]
        self.refused(world, "STALE_PRESENT", 2, "seek")

    def test_seek_target_never_presented(self):
        world = good_world()
        m = find(world, "main-s4.jsonl")
        dropped = presents(m, "seek")[1]
        m.events = [e for e in m.events if e is not dropped]
        self.refused(world, "MISSED_PRESENT", 4, "seek")

    def test_old_clip_shown_after_switch(self):
        world = good_world()
        aba = presents(find(world, "main-s1.jsonl"), "aba")
        aba[1]["clip"], aba[1]["digest"]["sha256"] = A, pixels(A, 10, 1)
        rows, _ = self.refused(world, "CROSS_CLIP")
        self.assertFalse([r for r in rows if r["scale"] == 1 and r["mode"] != "no-readback"])

    def test_unconsented_clip_token(self):
        world = good_world()
        find(world, "noreadback-s2.jsonl").head["clips"]["B"] = "f" * 16
        self.refused(world, "CROSS_CLIP")

    def test_aba_that_never_switches_clip(self):
        world = good_world()
        m = find(world, "main-s2.jsonl")
        for e in m.events:
            if e["kind"] == "clip_open" and e["token"] == B:
                e["token"] = A
        for p in presents(m, "aba"):
            p["clip"], p["digest"]["sha256"] = A, pixels(A, 10, 2)
            p["digest"].update(width=1920, height=1080)
        self.refused(world, "CLIP_REUSE", 2, "aba")

    def test_aba_return_with_other_pixels(self):
        world = good_world()
        presents(find(world, "main-s4.jsonl"), "aba")[2]["digest"]["sha256"] = pixels(A, 999, 4)
        self.refused(world, "STALE_PRESENT", 4, "aba")

    # missed presentation
    def test_presentation_painted_under_another_serial(self):
        world = good_world()
        presents(find(world, "main-s1.jsonl"), "cold")[1]["painted_serial"] = 1
        self.refused(world, "MISSED_PRESENT")

    def test_serial_going_backwards(self):
        world = good_world()
        p = presents(find(world, "main-s1.jsonl"), "cold")[2]
        p["serial"] = p["painted_serial"] = 1
        self.refused(world, "STALE_PRESENT")

    def test_truncated_session(self):
        world = good_world()
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "x.jsonl"
            path.write_text("\n".join(find(world, "main-s1.jsonl").text().splitlines()[:-1]) + "\n")
            with self.assertRaises(gpm.Refusal) as ctx:
                gpm.load_session(path)
            self.assertEqual(ctx.exception.code, "BAD_EVIDENCE")

    # GPU-PREVIEW-PRESENTATION-RUNTIME-1 r13 pass 1 (adversary 9d02f706 A3): a second end record after the real one,
    # whose counters declare a processing readback, was skipped (the first end had closed the phase) and the
    # no-readback cell was proven from the first end's zero counters
    def test_a_record_after_the_end_record_is_refused(self):
        late_end = {"kind": "end", "processing_readbacks": 1, "capture_readbacks": 0}
        world = good_world()
        n = find(world, "noreadback-s2.jsonl")
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / n.name
            path.write_text(n.text() + json.dumps(dict(late_end, seq=len(n.events) + 1)) + "\n")
            with self.assertRaises(gpm.Refusal) as ctx:
                gpm.load_session(path)
            self.assertEqual(ctx.exception.code, "BAD_EVIDENCE")
        # the same through assemble (parsed sessions): no record may follow an end, and no phase may open after one
        for extra in (late_end, {"kind": "phase", "phase": "cold"}):
            with self.subTest(extra=extra["kind"]):
                world = good_world()
                n = find(world, "noreadback-s2.jsonl")
                n.events.append(dict(extra))
                renumber(n)
                rows, refusals = assemble(world)
                self.assertTrue(any(r["code"] == "BAD_EVIDENCE" for r in refusals), refusals)
                self.assertNotIn((2, "no-readback"), {(r["scale"], r["mode"]) for r in rows})

    def test_unknown_record_kind(self):
        world = good_world()
        m = find(world, "main-s1.jsonl")
        m.events.insert(3, {"kind": "frame_drop"})
        renumber(m)
        self.refused(world, "BAD_EVIDENCE")

    def test_missing_cell(self):
        world = [s for s in good_world() if s.name != "noreadback-s4.jsonl"]
        self.refused(world, "MISSING", 4, "no-readback")

    # aspect
    def test_display_size_off_the_aspect_rule(self):
        world = good_world()
        presents(find(world, "main-s2.jsonl"), "aba")[1]["digest"]["height"] = 976   # B shown unstretched
        self.refused(world, "BAD_ASPECT", 2, "aba")

    def test_window_sized_digest(self):
        world = good_world()
        presents(find(world, "main-s1.jsonl"), "seek")[0]["digest"].update(width=1280, height=720)
        self.refused(world, "BAD_ASPECT", 1, "seek")

    # scale
    def test_unexpected_scale(self):
        world = good_world()
        for p in presents(find(world, "main-s4.jsonl"), "cold"):
            p["actual_scale"], p["digest"]["sha256"] = 2, pixels(A, p["frame"], 2)
        self.refused(world, "BAD_SCALE", 4, "cold")

    def test_clamp_without_declared_reason(self):
        world = good_world()
        for p in presents(find(world, "main-s2.jsonl"), "seek"):
            p["reason"] = ""
        self.refused(world, "BAD_SCALE", 2, "seek")

    def test_clamp_on_an_active_mode_below_8x(self):
        world = good_world()
        for p in presents(find(world, "noreadback-s2.jsonl"), "no-readback"):
            p["actual_scale"], p["reason"] = 1, gpm.DECLARED_CLAMP
            p["digest"]["sha256"] = pixels(A, p["frame"], 1)
        self.refused(world, "BAD_SCALE", 2, "no-readback")

    def test_8x_no_readback_must_be_clamped(self):
        world = good_world()
        for p in presents(find(world, "noreadback-s8.jsonl"), "no-readback"):
            p["actual_scale"], p["reason"] = 8, ""
            p["digest"]["sha256"] = pixels(A, p["frame"], 8)
        self.refused(world, "BAD_SCALE", 8, "no-readback")

    def test_requested_scale_disagrees_with_the_session(self):
        world = good_world()
        presents(find(world, "main-s2.jsonl"), "cold")[0]["requested_scale"] = 4
        self.refused(world, "BAD_SCALE", 2, "cold")

    # readback
    def test_processing_readback_in_no_readback_arm(self):
        world = good_world()
        find(world, "noreadback-s1.jsonl").events[-1]["processing_readbacks"] += 1
        self.refused(world, "READBACK", 1, "no-readback")

    def test_capture_readback_in_no_readback_arm(self):
        world = good_world()
        find(world, "noreadback-s2.jsonl").events[-1]["capture_readbacks"] += 1
        self.refused(world, "READBACK", 2, "no-readback")

    def test_no_readback_arm_off_the_texture_route_or_hashed_on_the_host(self):
        world = good_world()
        presents(find(world, "noreadback-s4.jsonl"), "no-readback")[0]["route"] = "readback"
        self.refused(world, "READBACK", 4, "no-readback")
        world = good_world()
        presents(find(world, "noreadback-s4.jsonl"), "no-readback")[0]["digest"]["basis"] = "presented_video_pixels"
        self.refused(world, "READBACK", 4, "no-readback")

    # fallback
    def test_no_readback_fallback(self):
        world = good_world()
        for p in presents(find(world, "noreadback-s1.jsonl"), "no-readback"):
            p["backend"], p["reason"] = "cpu-fallback", "CUDA_UNAVAILABLE"
        self.refused(world, "SILENT_FALLBACK", 1, "no-readback")

    def test_silent_backend_mix(self):
        world = good_world()
        presents(find(world, "main-s2.jsonl"), "cold")[1]["backend"] = "cpu-fallback"
        self.refused(world, "SILENT_FALLBACK", 2, "cold")

    def test_fallback_without_reason(self):
        world = good_world()
        for p in presents(find(world, "main-s1.jsonl"), "seek"):
            p["backend"], p["reason"], p["route"] = "cpu-fallback", "", "cpu"
        self.refused(world, "SILENT_FALLBACK", 1, "seek")

    def test_backend_claim_contradicted_by_route(self):
        world = good_world()
        presents(find(world, "main-s2.jsonl"), "cold")[0]["route"] = "cpu"     # "cuda" frame from the CPU pipeline
        self.refused(world, "SILENT_FALLBACK", 2, "cold")
        world = good_world()
        m = find(world, "main-s1.jsonl")
        for p in presents(m, "cold") + presents(m, "warm"):
            p["backend"], p["reason"] = "cpu-fallback", "CUDA_UNAVAILABLE"   # still on the CUDA readback route
        self.refused(world, "SILENT_FALLBACK", 1, "cold")

    # substitutes
    def test_substitute_images_are_refused(self):
        for basis in ("window_printwindow", "synthetic", "raw_texture", "gl_window_framebuffer", None):
            world = good_world()
            presents(find(world, "main-s1.jsonl"), "seek")[0]["digest"]["basis"] = basis
            self.refused(world, "SUBSTITUTE_IMAGE", 1, "seek")

    def test_unchanged_tail_image(self):
        world = good_world()
        cold = presents(find(world, "main-s2.jsonl"), "cold")
        cold[2]["digest"]["sha256"] = cold[1]["digest"]["sha256"]
        self.refused(world, "UNCHANGED_IMAGE")

    def test_zero_or_malformed_digest(self):
        for sha in ("0" * 64, "A" * 64, "abc"):
            world = good_world()
            presents(find(world, "noreadback-s1.jsonl"), "no-readback")[0]["digest"]["sha256"] = sha
            self.refused(world, "BAD_DIGEST", 1, "no-readback")

    # warm / cold / looping
    def test_warm_with_other_pixels_or_frames(self):
        world = good_world()
        presents(find(world, "main-s1.jsonl"), "warm")[0]["digest"]["sha256"] = pixels(A, 77, 1)
        self.refused(world, "NOT_WARM", 1, "warm")
        world = good_world()
        w = presents(find(world, "main-s2.jsonl"), "warm")[2]
        w["frame"], w["digest"]["sha256"] = 13, pixels(A, 13, 2)
        self.refused(world, "NOT_WARM", 2, "warm")

    def test_warm_from_another_process(self):
        world = good_world()
        m = find(world, "main-s4.jsonl")
        start = next(i for i, e in enumerate(m.events) if e.get("phase") == "warm")
        stop = next(i for i, e in enumerate(m.events) if e.get("phase") == "seek")
        del m.events[start:stop]
        w = Session(4, 999, "warm-elsewhere-s4.jsonl")
        w.open(A)
        w.phase("warm")
        for f in (10, 11, 12):
            w.present(A, f, 4)
        w.end()
        self.refused(world + [w], "NOT_WARM", 4, "warm")

    def test_looping_is_refused(self):
        world = good_world()
        find(world, "main-s1.jsonl").head["loop"] = True
        self.refused(world, "LOOPING")
        world = good_world()
        m = find(world, "main-s2.jsonl")
        m.events.insert(5, {"kind": "loop"})
        renumber(m)
        self.refused(world, "LOOPING")

    def test_cold_must_open_a_fresh_process(self):
        world = good_world()
        m = find(world, "main-s1.jsonl")
        m.events.insert(1, {"kind": "phase", "phase": "pause", "processing_readbacks": 0, "capture_readbacks": 0})
        renumber(m)
        rows, refusals = assemble(world)
        self.assertTrue([r for r in refusals if r.get("mode") == "cold" and r["code"] == "NOT_COLD"], refusals)
        self.assertNotIn((1, "cold"), {(r["scale"], r["mode"]) for r in rows})

    def test_duplicate_cell_is_refused_not_chosen(self):
        world = good_world()
        extra = Session(2, 777, "again-s2.jsonl")
        extra.open(A)
        extra.phase("no-readback")
        extra.present(A, 30, 2, route=gpm.NO_READBACK_ROUTE, basis=gpm.NO_READBACK_BASIS)
        extra.end()
        self.refused(world + [extra], "DUPLICATE", 2, "no-readback")

    # provenance and self-signing
    def test_unbound_binaries_and_wrong_host(self):
        world = good_world()
        find(world, "main-s1.jsonl").head["exe_sha256"] = "c" * 64
        self.refused(world, "UNBOUND_BINARY")
        world = good_world()
        find(world, "main-s1.jsonl").head["host"] = "ultra-magnus"
        self.refused(world, "WRONG_HOST")

    def test_never_writes_a_reference_or_under_approved(self):
        for path in (Path("state/approved/bachelor/preview-matrix.json"), Path("x/preview-reference.json")):
            with self.assertRaises(gpm.Refusal) as ctx:
                gpm._no_approved(path)
            self.assertEqual(ctx.exception.code, "SELF_SIGNED")

    def test_only_the_two_consented_clips(self):
        registry = gpm.committed_consent(ROOT)
        for host in gpm.HOSTS:
            for clip in gpm.CONSENTED_CLIPS:
                gpm.require_consent(registry, host, clip)
        with self.assertRaises(gpm.Refusal) as ctx:
            gpm.require_consent(registry, "bachelor", "M16-1457")
        self.assertEqual(ctx.exception.code, "CLIP_NOT_APPROVED")
        forged = {"records": [{"venue": "bachelor", "clipId": "M16-1243", "ownerLine": "CLIP bachelor: M16-1243",
                               "ownerLineSha256": "0" * 64, "recordedBy": "owner"}]}
        with self.assertRaises(gpm.Refusal):
            gpm.require_consent(forged, "bachelor", "M16-1243")


class CommandLineTests(unittest.TestCase):
    def setup_request(self, tmp):
        req = tmp / "request"
        req.mkdir()
        (req / "request.json").write_text(json.dumps({"source": SOURCE, "host": "bachelor", "attempt": 1,
                                                      "cases": ["preview"]}))
        (req / "binding.json").write_text(json.dumps(dict(BINDING, archive="d" * 64)))
        ev = tmp / "evidence"
        ev.mkdir()
        for s in good_world():
            (ev / s.name).write_text(s.text())
        (tmp / "a.bin").write_bytes(CLIP_A_BYTES)
        (tmp / "b.bin").write_bytes(CLIP_B_BYTES)
        return req, ev

    def argv(self, tmp, req, ev, out, b_id="M16-1456"):
        return ["--request", str(req), "--evidence", str(ev), "--clip", f"A=M16-1243={tmp / 'a.bin'}",
                "--clip", f"B={b_id}={tmp / 'b.bin'}", "--out", str(out), "--repo", str(ROOT)]

    def test_end_to_end(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            out = tmp / "out" / "preview-matrix.json"
            self.assertEqual(gpm.main(self.argv(tmp, req, ev, out), FOOTAGE_TABLE), 0)
            doc = json.loads(out.read_text())
            self.assertEqual((doc["status"], doc["running"], len(doc["preview"])), ("measured", False, 24))
            self.assertEqual(doc["clips"]["B"]["clip_id"], "M16-1456")
            self.assertNotIn(str(tmp).replace("\\", "\\\\"), out.read_text())   # no venue path leaves the venue
            check_preview(doc["preview"], pin_from(doc["preview"]))

    def test_partial_and_refusals(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            (ev / "noreadback-s8.jsonl").unlink()
            out = tmp / "out" / "preview-matrix.json"
            self.assertEqual(gpm.main(self.argv(tmp, req, ev, out), FOOTAGE_TABLE), 1)
            doc = json.loads(out.read_text())
            self.assertEqual((doc["status"], len(doc["preview"])), ("partial", 23))
            self.assertEqual(gpm.main(self.argv(tmp, req, ev, tmp / "approved" / "m.json"), FOOTAGE_TABLE), 1)
            self.assertFalse((tmp / "approved").exists())
            (req / "binding.json").unlink()
            self.assertEqual(gpm.main(self.argv(tmp, req, ev, out), FOOTAGE_TABLE), 1)

    def test_unapproved_clip_id_or_unverified_footage(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            self.assertEqual(gpm.main(self.argv(tmp, req, ev, tmp / "o.json", "M16-1457"), FOOTAGE_TABLE), 1)
            self.assertFalse((tmp / "o.json").exists())
            (tmp / "b.bin").write_bytes(CLIP_B_BYTES + b"x")   # content no longer the consented bytes
            self.assertEqual(gpm.main(self.argv(tmp, req, ev, tmp / "o.json"), FOOTAGE_TABLE), 1)
            self.assertFalse((tmp / "o.json").exists())

    # GPU-PREVIEW-PRESENTATION-RUNTIME-1 r13 pass 1 (adversary 9d02f706 A7): wrong-shaped JSON (an array where an object
    # is read) escaped main as AttributeError/TypeError with a traceback and no typed refusal
    def test_wrong_shaped_json_is_a_typed_refusal(self):
        import contextlib
        import io

        def first_line_array(req, ev):
            p = ev / "noreadback-s2.jsonl"
            lines = p.read_text().splitlines()
            p.write_text("\n".join(["[]"] + lines[1:]) + "\n")

        def record_array(req, ev):
            p = ev / "noreadback-s2.jsonl"
            lines = p.read_text().splitlines()
            p.write_text("\n".join(lines[:2] + ["[1]"] + lines[2:]) + "\n")

        def present_field(field, value):
            def mutate(req, ev):
                p = ev / "main-s2.jsonl"
                events = [json.loads(ln) for ln in p.read_text().splitlines()]
                at = next(i for i, e in enumerate(events) if e.get("kind") == "present")
                events[at][field] = value
                p.write_text("\n".join(json.dumps(e) for e in events) + "\n")
            return mutate

        def clips_array(req, ev):
            p = ev / "main-s2.jsonl"
            events = [json.loads(ln) for ln in p.read_text().splitlines()]
            events[0]["clips"] = {"A": [], "B": B}
            p.write_text("\n".join(json.dumps(e) for e in events) + "\n")

        def binding_array(req, ev):
            (req / "binding.json").write_text("[]")

        cases = {"first line []": first_line_array, "record [1]": record_array,
                 "digest [1]": present_field("digest", [1]), "backend []": present_field("backend", []),
                 "clips.A []": clips_array, "binding []": binding_array}
        for name, mutate in cases.items():
            with self.subTest(case=name), tempfile.TemporaryDirectory() as t:
                tmp = Path(t)
                req, ev = self.setup_request(tmp)
                mutate(req, ev)
                err = io.StringIO()
                with contextlib.redirect_stderr(err):
                    self.assertEqual(gpm.main(self.argv(tmp, req, ev, tmp / "o.json"), FOOTAGE_TABLE), 1)
                self.assertIn("REFUSED ", err.getvalue())
                self.assertNotIn("Traceback", err.getvalue())

    # r13 pass 1 (adversary 9d02f706 A4): load_session parsed one read of the file and hashed a second one, so a file
    # replaced between the two named a sha256 whose bytes were never checked
    def test_the_evidence_hash_is_of_the_bytes_that_were_parsed(self):
        from unittest import mock
        world = good_world()
        first = find(world, "noreadback-s2.jsonl").text().encode()
        second = find(world, "main-s2.jsonl").text().encode()
        reads = []

        def read_bytes(self_path):
            reads.append("bytes")
            return first if len(reads) == 1 else second

        def read_text(self_path, encoding=None, errors=None):
            reads.append("text")
            return (first if len(reads) == 1 else second).decode(encoding or "utf-8")

        with mock.patch.object(Path, "read_bytes", read_bytes), mock.patch.object(Path, "read_text", read_text):
            s = gpm.load_session(Path("noreadback-s2.jsonl"))
        parsed = [json.loads(ln) for ln in first.decode().splitlines()]
        self.assertEqual(s["events"], parsed[1:])
        self.assertEqual(s["sha256"], hashlib.sha256(first).hexdigest())
        self.assertEqual(len(reads), 1, reads)

    # r13 pass 1 (adversary 9d02f706 A9): every run staged its document at out.with_suffix(".tmp"), one name shared by
    # concurrent runs and by outputs that differ only in suffix (an output ending in .tmp was its own temp)
    def test_the_output_is_staged_under_a_name_no_other_run_shares(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            out = tmp / "out" / "preview-matrix.json"
            (tmp / "out" / "preview-matrix.tmp").mkdir(parents=True)   # another run's name, or a stale one
            self.assertEqual(gpm.main(self.argv(tmp, req, ev, out), FOOTAGE_TABLE), 0)
            self.assertEqual(json.loads(out.read_text())["status"], "measured")
            self.assertEqual(sorted(p.name for p in (tmp / "out").iterdir()), ["preview-matrix.json", "preview-matrix.tmp"])
            dot_tmp = tmp / "out" / "m.tmp"
            self.assertEqual(gpm.main(self.argv(tmp, req, ev, dot_tmp), FOOTAGE_TABLE), 0)
            self.assertEqual(json.loads(dot_tmp.read_text())["status"], "measured")
            self.assertEqual(sorted(p.name for p in (tmp / "out").iterdir()),
                             ["m.tmp", "preview-matrix.json", "preview-matrix.tmp"])

    # r13 pass 1 (adversary 9d02f706 A11): the consent read's git inherited GIT_TRACE and appended to a file the caller named
    def test_the_consent_read_writes_no_inherited_git_trace(self):
        from unittest import mock
        with tempfile.TemporaryDirectory() as t:
            trace = Path(t) / "trace.txt"
            trace.write_text("")
            env = dict(os.environ, GIT_TRACE=str(trace), GIT_TRACE2=str(trace), GIT_TRACE_SETUP=str(trace))
            with mock.patch.dict(os.environ, env, clear=True):
                registry = gpm.committed_consent(ROOT)
            self.assertIsInstance(registry, dict)
            self.assertEqual(trace.read_text(), "")

    def test_missing_part_never_prints_its_path(self):
        import contextlib
        import io
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            table = {"clips": {"M16-1243": FOOTAGE_TABLE["clips"]["M16-1243"],
                               "M16-1456": FOOTAGE_TABLE["clips"]["M16-1456"]}}
            argv = self.argv(tmp, req, ev, tmp / "o.json")
            argv[argv.index(f"A=M16-1243={tmp / 'a.bin'}")] = f"A=M16-1243={tmp / 'secret-name.bin'}"
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                self.assertEqual(gpm.main(argv, table), 1)
            self.assertNotIn("secret-name", err.getvalue())
            self.assertNotIn(str(tmp), err.getvalue())


class AdversaryR14Tests(unittest.TestCase):
    """GPU-PREVIEW-PRESENTATION-RUNTIME-1 r14: adversary 57fe0914 A6-A18, each input fed as the finding gives it."""

    def cell_refused(self, world, scale, mode, binding=BINDING):
        rows, refusals = gpm.assemble([s.parsed() for s in world], binding, "bachelor", CLIPS)
        self.assertNotIn((scale, mode), {(r["scale"], r["mode"]) for r in rows})
        self.assertTrue(refusals)
        return rows, refusals

    def cli(self, world, mutate=None, out_name="preview-matrix.json"):
        import contextlib
        import io
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = CommandLineTests.setup_request(None, tmp)
            for p in ev.iterdir():
                p.unlink()
            for s in world:
                (ev / s.name).write_text(s.text())
            if mutate:
                mutate(tmp, req, ev)
            out = tmp / "out" / out_name
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                rc = gpm.main(CommandLineTests.argv(None, tmp, req, ev, out), FOOTAGE_TABLE)
            text = out.read_text() if out.exists() else None
            return rc, text, err.getvalue()

    # A6: booleans and integral floats are not the schema's integers
    def test_a6_bool_and_float_are_not_integers(self):
        def nr_actual_true(w):
            for p in presents(find(w, "noreadback-s1.jsonl"), "no-readback"):
                p["actual_scale"] = True
            return 1, "no-readback"

        def nr_requested_true(w):
            presents(find(w, "noreadback-s1.jsonl"), "no-readback")[0]["requested_scale"] = True
            return 1, "no-readback"

        def nr_painted_true(w):
            p = presents(find(w, "noreadback-s1.jsonl"), "no-readback")[0]
            p["serial"], p["painted_serial"] = 1, True
            return 1, "no-readback"

        def nr_width_float(w):
            p = presents(find(w, "noreadback-s1.jsonl"), "no-readback")[0]
            p["digest"]["width"] = float(p["digest"]["width"])
            return 1, "no-readback"

        def seek_target_float(w):
            next(e for e in find(w, "main-s1.jsonl").events if e["kind"] == "seek")["target_frame"] = 40.0
            return 1, "seek"

        def pause_frame_float(w):
            next(e for e in find(w, "main-s1.jsonl").events if e["kind"] == "pause")["frame"] = 21.0
            return 1, "pause"

        for mutate in (nr_actual_true, nr_requested_true, nr_painted_true, nr_width_float, seek_target_float,
                       pause_frame_float):
            with self.subTest(case=mutate.__name__):
                world = good_world()
                scale, mode = mutate(world)
                self.cell_refused(world, scale, mode)

    # A7: a duplicate key is refused, never resolved to its last occurrence
    def test_a7_duplicate_json_keys_are_refused(self):
        n = find(good_world(), "noreadback-s1.jsonl")
        lines = n.text().splitlines()
        end = json.loads(lines[-1])
        lines[-1] = ('{"capture_readbacks":1,"capture_readbacks":0,"kind":"end","processing_readbacks":0,"seq":%d}'
                     % end["seq"])
        with tempfile.TemporaryDirectory() as t:
            p = Path(t) / "noreadback-s1.jsonl"
            p.write_text("\n".join(lines) + "\n")
            with self.assertRaises(gpm.Refusal) as ctx:
                gpm.load_session(p)
            self.assertEqual(ctx.exception.code, "BAD_EVIDENCE")

        def dup_binding(tmp, req, ev):
            body = json.dumps(dict(BINDING, archive="d" * 64))
            (req / "binding.json").write_text(body[:-1] + ', "exe": "' + "c" * 64 + '"}')
        rc, text, _ = self.cli(good_world(), dup_binding)
        self.assertEqual((rc, text), (1, None))

    # A8: blank binaries on both sides are unbound, not equal
    def test_a8_blank_binaries_are_unbound(self):
        world = good_world()
        for s in world:
            s.head["exe_sha256"] = s.head["dll_sha256"] = ""
        rows, refusals = gpm.assemble([s.parsed() for s in world], dict(BINDING, exe="", dll=""), "bachelor", CLIPS)
        self.assertEqual(rows, [])
        self.assertTrue(refusals and all(r["code"] in ("UNBOUND_BINARY", "MISSING") for r in refusals), refusals)

        def blank(tmp, req, ev):
            (req / "binding.json").write_text(json.dumps(dict(BINDING, exe="", dll="", archive="d" * 64)))
        rc, text, _ = self.cli(world, blank)
        self.assertEqual(rc, 1)

    # A9: the last playing presentation before Pause carries a valid digest, route and backend
    def test_a9_pause_lead_in_is_checked(self):
        world = good_world()
        m = find(world, "main-s1.jsonl")
        pause_at = next(i for i, e in enumerate(m.events) if e["kind"] == "pause")
        lead = m.events[pause_at - 1]
        self.assertEqual((lead["kind"], lead["frame"]), ("present", 21))
        lead["backend"] = lead["route"] = None
        lead["digest"] = {"basis": "unavailable", "failure": "gpu_digest_draw_failed"}
        self.cell_refused(world, 1, "pause")

    # A10: a seek's request_serial is the last presentation serial before it
    def test_a10_seek_request_serial_is_bound_to_the_last_presentation(self):
        world = good_world()
        next(e for e in find(world, "main-s1.jsonl").events if e["kind"] == "seek")["request_serial"] = -1
        self.cell_refused(world, 1, "seek")

    # A11: a frame number is a uint32 VIDF number, never the runtime's -1 sentinel or wider
    def test_a11_frame_is_a_uint32(self):
        for frame in (-1, 1 << 32):
            with self.subTest(frame=frame):
                world = good_world()
                presents(find(world, "noreadback-s1.jsonl"), "no-readback")[0]["frame"] = frame
                self.cell_refused(world, 1, "no-readback")

    # A12: each readback-route presentation is a processing readback
    def test_a12_readback_route_frames_are_counted(self):
        world = good_world()
        m = find(world, "main-s1.jsonl")
        for e in m.events:
            if e["kind"] in ("phase", "end"):
                e["processing_readbacks"] = 0
        self.cell_refused(world, 1, "cold")

    # A13: the clip facts come from the bytes that were content-checked, not from a later reopen of the name
    def test_a13_clip_header_is_read_from_the_verified_bytes(self):
        from unittest import mock
        other = header_bytes(1920, 1080, 1, 0, 1, 0, 0x9999)
        real = gpm.verify_footage

        def verify_then_swap(clip_id, parts, table=None):
            real(clip_id, parts, table)
            if clip_id == "M16-1243":
                Path(parts[0]).write_bytes(other)

        with mock.patch.object(gpm, "verify_footage", verify_then_swap):
            rc, text, _ = self.cli(good_world())
        self.assertEqual(rc, 1)
        if text is not None:
            self.assertNotEqual(json.loads(text)["clips"]["A"]["token"], clip_from(other, "M16-1243", "A")["token"])

    # A14: the owner line is exactly 'CLIP <venue>: <clip id>' for the record's own venue and clip
    def test_a14_owner_line_is_exact(self):
        def rec(venue, clip, line):
            return {"records": [{"venue": venue, "clipId": clip, "recordedBy": "owner", "ownerLine": line,
                                 "ownerLineSha256": hashlib.sha256(line.encode()).hexdigest()}]}
        for line in ("CLIP ultramagnus: M16-1243", "CLIP bachelor: M16-12430", "CLIP bachelor: M16-1243 and more"):
            with self.subTest(line=line), self.assertRaises(gpm.Refusal):
                gpm.require_consent(rec("bachelor", "M16-1243", line), "bachelor", "M16-1243")
        gpm.require_consent(rec("bachelor", "M16-1243", "CLIP bachelor: M16-1243"), "bachelor", "M16-1243")
        gpm.require_consent(rec("ultra-magnus", "M16-1456", "CLIP ultramagnus: M16-1456"), "ultra-magnus", "M16-1456")
        gpm.require_consent(rec("ultra-magnus", "M16-1456", "CLIP ultra-magnus: M16-1456"), "ultra-magnus", "M16-1456")

    # A15: a truncated session still yields a partial matrix (running:false, its refusal listed)
    def test_a15_truncated_session_still_writes_the_partial_matrix(self):
        def truncate(tmp, req, ev):
            p = ev / "main-s2.jsonl"
            p.write_text("\n".join(p.read_text().splitlines()[:-1]) + "\n")
            (tmp / "out").mkdir()
            (tmp / "out" / "preview-matrix.json").write_text('{"status": "measured", "old": true}')
        rc, text, _ = self.cli(good_world(), truncate)
        self.assertEqual(rc, 1)
        doc = json.loads(text)
        self.assertEqual((doc["status"], doc["running"], len(doc["preview"])), ("partial", False, 19))
        self.assertNotIn("old", doc)
        self.assertTrue(any(r.get("session") == "main-s2.jsonl" and r["code"] == "BAD_EVIDENCE"
                            for r in doc["refusals"]))

    # A16: the staging name does not grow with the destination name
    def test_a16_staging_name_is_short(self):
        from unittest import mock
        seen = []
        real = tempfile.mkstemp

        def capture(*a, **kw):
            seen.append(kw)
            return real(*a, **kw)
        with mock.patch.object(gpm.tempfile, "mkstemp", capture):
            rc, _, _ = self.cli(good_world(), out_name="m" * 120 + ".json")
        self.assertEqual(rc, 0)
        self.assertTrue(seen)
        for kw in seen:
            self.assertLessEqual(len(kw.get("prefix", "")) + len(kw.get("suffix", "")) + 8, 32, kw)

    # r17 (adversary 3f565770 A4, producer sibling gpu_preview_matrix.py:812/814): another writer replaces the returned
    # staging file after this run closed it and before os.replace. Its bytes ({}) must never be published as a success:
    # the run checks the published bytes against the matrix it wrote and refuses (exit 1) with nothing of its own claimed.
    def test_r17_a4_a_replaced_staging_file_is_never_published_as_success(self):
        from unittest import mock
        real_replace = os.replace
        swapped = []

        def swap_then_replace(src, dst, *a, **kw):
            if str(src).endswith(".staging") and not swapped:
                Path(src).write_text("{}\n")
                swapped.append(str(src))
            return real_replace(src, dst, *a, **kw)
        with mock.patch.object(gpm.os, "replace", swap_then_replace):
            rc, text, err = self.cli(good_world())
        self.assertTrue(swapped)
        self.assertEqual(rc, 1)
        self.assertIn("REFUSED PUBLISH_REPLACED", err)
        self.assertEqual(text, "{}\n")   # the other writer's file is left as it is (not provably this run's to delete)

    # r17 control: an untouched staging file is published whole and the run succeeds
    def test_r17_a4_control_an_untouched_staging_file_is_published(self):
        rc, text, err = self.cli(good_world())
        self.assertEqual(rc, 0, err)
        self.assertEqual(json.loads(text)["status"], "measured")

    # A17: assemble's own contract refuses a session with no end and a wrong-shaped field (no exception)
    def test_a17_assemble_refuses_truncated_and_wrong_shaped_sessions(self):
        world = good_world()
        extra = copy.deepcopy(find(world, "main-s1.jsonl").parsed())
        extra["name"], extra["events"] = "extra.jsonl", []
        rows, refusals = gpm.assemble([s.parsed() for s in world] + [extra], BINDING, "bachelor", CLIPS)
        self.assertTrue(any(r.get("session") == "extra.jsonl" for r in refusals), refusals)
        world = good_world()
        presents(find(world, "noreadback-s1.jsonl"), "no-readback")[0]["digest"] = [1]
        rows, refusals = gpm.assemble([s.parsed() for s in world], BINDING, "bachelor", CLIPS)
        self.assertTrue(any(r.get("session") == "noreadback-s1.jsonl" and r["code"] == "BAD_EVIDENCE"
                            for r in refusals), refusals)

    # A18: no path reaches the matrix, from a refusal detail or from an accepted row's reason
    def test_a18_the_matrix_never_carries_a_path(self):
        def basis(w):
            presents(find(w, "main-s1.jsonl"), "cold")[0]["digest"]["basis"] = "C:/private/capture.png"

        def reason(w):
            for p in presents(find(w, "main-s1.jsonl"), "cold"):
                p["backend"], p["route"], p["reason"] = "cpu-fallback", "cpu", "C:/private/capture.png"

        for mutate in (basis, reason):
            with self.subTest(case=mutate.__name__):
                world = good_world()
                mutate(world)
                rc, text, err = self.cli(world)
                self.assertEqual(rc, 1)
                self.assertNotIn("private", text)
                self.assertNotIn("private", err)


class AdversaryR15Tests(unittest.TestCase):
    """GPU-PREVIEW-PRESENTATION-RUNTIME-1 r15: adversary 3f4185a1 A5-A13 (producer), each input as the finding gives it."""

    cell_refused = AdversaryR14Tests.cell_refused
    cli = AdversaryR14Tests.cli

    # A5: an unreadable or over-long evidence file is one refusal in a rewritten partial matrix, never a traceback
    # that leaves an older measured matrix standing at --out
    def test_a5_an_unloadable_file_still_rewrites_the_matrix(self):
        def huge_int(tmp, req, ev):
            (ev / "zz-huge.jsonl").write_text('{"schema":"x","pid":' + "9" * 5000 + "}\n")

        def unreadable(tmp, req, ev):
            (ev / "zz-dir.jsonl").mkdir()  # listed by the glob, and read_bytes raises an OSError (as a sharing violation does)

        for mutate in (huge_int, unreadable):
            with self.subTest(case=mutate.__name__):
                def with_old(tmp, req, ev, mutate=mutate):
                    (tmp / "out").mkdir(exist_ok=True)
                    (tmp / "out" / "preview-matrix.json").write_text('{"status":"measured","old":true}')
                    mutate(tmp, req, ev)
                rc, text, err = self.cli(good_world(), with_old)
                self.assertEqual(rc, 1, err)
                doc = json.loads(text)
                self.assertEqual(doc["status"], "partial")
                self.assertNotIn("old", doc)
                self.assertTrue(any(r.get("session", "").startswith("zz-") for r in doc["refusals"]), doc["refusals"])

    # A6: the pause row's playing lead-in obeys the per-presentation scale rule (8 for requested 2, no clamp reason)
    def test_a6_the_pause_lead_in_obeys_the_scale_rule(self):
        world = good_world()
        presents(find(world, "main-s2.jsonl"), "pause")[0]["actual_scale"] = 8
        self.cell_refused(world, 2, "pause")

    # A7: a clip switch is an aba event only; a seek or pause phase that opens clip B is refused
    def test_a7_a_clip_switch_outside_aba_is_refused(self):
        def seek_switch(w):
            m = find(w, "main-s2.jsonl")
            i = next(i for i, e in enumerate(m.events) if e["kind"] == "seek")
            target = m.events[i + 1]
            m.events.insert(i + 1, {"kind": "clip_open", "token": B})
            target["clip"] = B
            target["digest"]["width"], target["digest"]["height"] = CLIPS["B"]["display_width"], CLIPS["B"]["display_height"]
            j = next(k for k, e in enumerate(m.events) if k > i + 2 and e["kind"] == "seek")
            m.events.insert(j, {"kind": "clip_open", "token": A})
            renumber(m)
            return 2, "seek"

        def pause_switch(w):
            m = find(w, "main-s2.jsonl")
            i = next(i for i, e in enumerate(m.events) if e["kind"] == "pause")
            m.events.insert(i + 1, {"kind": "clip_open", "token": B})
            p = m.events[i + 2]
            p["clip"] = B
            p["digest"]["width"], p["digest"]["height"] = CLIPS["B"]["display_width"], CLIPS["B"]["display_height"]
            j = next(k for k, e in enumerate(m.events) if e["kind"] == "phase" and e["phase"] == "aba")
            m.events.insert(j, {"kind": "clip_open", "token": A})
            renumber(m)
            return 2, "pause"

        for mutate in (seek_switch, pause_switch):
            with self.subTest(case=mutate.__name__):
                world = good_world()
                scale, mode = mutate(world)
                self.cell_refused(world, scale, mode)

    # A8: the header's slots bind the records: a session that plays slot B's clip as A is refused
    def test_a8_swapped_clip_tokens_are_refused(self):
        world = good_world()
        m = find(world, "main-s2.jsonl")
        swap = {A: B, B: A}
        for e in m.events:
            if e["kind"] == "clip_open":
                e["token"] = swap[e["token"]]
            elif e["kind"] == "present":
                e["clip"] = swap[e["clip"]]
                info = CLIPS["A"] if e["clip"] == A else CLIPS["B"]
                e["digest"]["width"], e["digest"]["height"] = info["display_width"], info["display_height"]
                e["digest"]["sha256"] = pixels(e["clip"], e["frame"], e["actual_scale"])
        rows, _ = gpm.assemble([s.parsed() for s in world], BINDING, "bachelor", CLIPS)
        self.assertFalse([r for r in rows if r["scale"] == 2 and r["mode"] != "no-readback"], rows)

    # A10: a cpu-fallback reason is a reason, not blank space
    def test_a10_a_blank_fallback_reason_is_refused(self):
        for reason in (" ", "  ", " x"):
            with self.subTest(reason=reason):
                world = good_world()
                for p in presents(find(world, "main-s2.jsonl"), "cold"):
                    p["backend"], p["route"], p["reason"] = "cpu-fallback", "cpu", reason
                self.cell_refused(world, 2, "cold")

    # A13: a seek binds the serial before it and belongs to the seek phase
    def test_a13_a_seek_outside_the_seek_phase_or_with_a_wrong_serial_is_refused(self):
        world = good_world()
        m = find(world, "main-s2.jsonl")
        i = next(i for i, e in enumerate(m.events) if e["kind"] == "phase" and e["phase"] == "warm")
        m.events.insert(i + 1, {"kind": "seek", "request_serial": -1, "target_frame": 4294967295})
        renumber(m)
        rows, refusals = gpm.assemble([s.parsed() for s in world], BINDING, "bachelor", CLIPS)
        self.assertNotIn((2, "warm"), {(r["scale"], r["mode"]) for r in rows})
        self.assertTrue(refusals)


class AdversaryR15Pass2Tests(unittest.TestCase):
    """GPU-PREVIEW-PRESENTATION-RUNTIME-1 r15: adversary 3f565770 A2, A5, A7 (producer), each input as the finding gives it."""

    cell_refused = AdversaryR14Tests.cell_refused
    cli = AdversaryR14Tests.cli

    # A2: the declared CUDA clamp exists only on the texture route (PreviewPresentationEvidence.cpp:416 writes
    # undeclared_scale_change on the readback route), so a clamp claimed on the readback route is refused
    def test_a2_a_clamp_on_the_readback_route_is_refused(self):
        world = good_world()
        m = find(world, "main-s8.jsonl")
        for e in m.events:
            if e["kind"] == "present":
                e["route"] = "readback"
        for mode in ("cold", "warm", "seek", "pause", "aba"):
            with self.subTest(mode=mode):
                self.cell_refused(world, 8, mode)

    # A5: a presentation without its reason field is refused, never read as an empty reason
    def test_a5_a_missing_reason_field_is_refused(self):
        world = good_world()
        for s in world:
            for e in s.events:
                if e["kind"] == "present" and e.get("reason") == "":
                    del e["reason"]
        rows, refusals = gpm.assemble([s.parsed() for s in world], BINDING, "bachelor", CLIPS)
        self.assertFalse([r for r in rows if r["reason"] == ""], rows)
        self.assertTrue(refusals)

    # A7 (LR-01): a pinned lying-input regression for every request-identity comparison
    def test_a7_header_slot_declarations_are_bound(self):
        world = good_world()
        find(world, "main-s2.jsonl").head["clips"] = {"A": B, "B": A}
        rows, refusals = gpm.assemble([s.parsed() for s in world], BINDING, "bachelor", CLIPS)
        self.assertFalse([r for r in rows if r["scale"] == 2 and r["mode"] != "no-readback"], rows)
        self.assertTrue(any(r.get("session") == "main-s2.jsonl" and r["code"] == "CROSS_CLIP" for r in refusals),
                        refusals)

    def test_a7_header_source_is_bound(self):
        world = good_world()
        find(world, "main-s2.jsonl").head["source"] = "1" * 40
        rows, refusals = gpm.assemble([s.parsed() for s in world], BINDING, "bachelor", CLIPS)
        self.assertFalse([r for r in rows if r["scale"] == 2 and r["mode"] != "no-readback"], rows)
        self.assertTrue(any(r.get("session") == "main-s2.jsonl" and r["code"] == "UNBOUND_BINARY" for r in refusals),
                        refusals)

    def test_a7_request_and_binding_host_and_source_lie_alone(self):
        def edit(name, key, value):
            def mutate(tmp, req, ev):
                doc = json.loads((req / name).read_text())
                doc[key] = value
                (req / name).write_text(json.dumps(doc))
            return mutate

        cases = {"binding.host": edit("binding.json", "host", "ultra-magnus"),
                 "request.host": edit("request.json", "host", "ultra-magnus"),
                 "binding.source": edit("binding.json", "source", "1" * 40),
                 "request.source": edit("request.json", "source", "1" * 40)}
        for name, mutate in cases.items():
            with self.subTest(case=name):
                rc, text, err = self.cli(good_world(), mutate)
                self.assertEqual(rc, 1, err)
                self.assertIn("REFUSED WRONG_HOST", err)
                self.assertIsNone(text)


class AdversaryR18Tests(unittest.TestCase):
    """GPU-PREVIEW-PRESENTATION-RUNTIME-1 r18: adversary bbb82791 A5, A7 (producer), each input as the finding gives it."""

    cell_refused = AdversaryR14Tests.cell_refused

    # A5: the pause row's playing lead-in is held to the row's backend and routes, not only to the per-presentation rules
    def test_a5_a_fallback_presentation_in_the_pause_lead_in_costs_the_cell(self):
        world = good_world()
        m = find(world, "main-s2.jsonl")
        pause_at = next(i for i, e in enumerate(m.events) if e["kind"] == "pause")
        lead = m.events[pause_at - 1]
        self.assertEqual(lead["kind"], "present")
        lead.update(backend="cpu-fallback", route="cpu", reason="recon_busy")
        _, refusals = self.cell_refused(world, 2, "pause")
        self.assertIn("SILENT_FALLBACK", {r["code"] for r in refusals})

    # A7: a session with its header and no phase (only an end record) is malformed and costs one refusal
    def test_a7_a_session_with_no_phase_costs_a_refusal(self):
        world = good_world()
        sessions = [s.parsed() for s in world]
        extra = copy.deepcopy(find(world, "main-s2.jsonl").parsed())
        extra["name"] = "main-s2-extra.jsonl"
        extra["events"] = [{"kind": "end", "seq": 1}]
        rows, refusals = gpm.assemble(sessions + [extra], BINDING, "bachelor", CLIPS)
        self.assertEqual(len([r for r in refusals if r["code"] == "BAD_EVIDENCE"]), 1, refusals)


class AdversaryR20Tests(unittest.TestCase):
    """GPU-PREVIEW-PRESENTATION-RUNTIME-1 r20: adversary 806ed385 A2 (producer), the input as the finding gives it."""

    def refused_self_signed(self, path: Path) -> None:
        with self.assertRaises(gpm.Refusal, msg=repr(str(path))) as ctx:
            gpm._no_approved(path)
        self.assertEqual(ctx.exception.code, "SELF_SIGNED")

    # A2: Win32 drops a component's trailing dots and spaces, so 'preview-reference.json.' opens the reference itself
    def test_a2_a_trailing_dot_alias_of_the_reference_is_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.refused_self_signed(Path(tmp) / "preview-reference.json.")

    # A2 class: every Win32 spelling of the reference or of an approved directory, generated, against the one oracle
    # (the leaf Win32 opens: trailing dots and spaces dropped, a ':stream' suffix naming a stream of the same file)
    def test_a2_every_win32_alias_spelling_is_refused(self):
        tails = ["", ".", " ", "..", ". ", " .", "...", " . ", "::$DATA", ":x"]
        with tempfile.TemporaryDirectory() as tmp:
            for tail in tails:
                for case in ("preview-reference.json", "PREVIEW-REFERENCE.JSON", "Preview-Reference.Json"):
                    self.refused_self_signed(Path(tmp) / (case + tail))
                for directory in ("approved", "APPROVED"):
                    self.refused_self_signed(Path(tmp) / (directory + tail if ":" not in tail else directory)
                                             / "bachelor" / "preview-matrix.json")
            # the oracle's other side: names Win32 keeps apart from the reference are still written
            for name in ("preview-reference.json.bak", "preview-reference.jsonx", "x.preview-reference.json",
                         "preview-matrix.json"):
                gpm._no_approved(Path(tmp) / name)


if __name__ == "__main__":
    unittest.main()
