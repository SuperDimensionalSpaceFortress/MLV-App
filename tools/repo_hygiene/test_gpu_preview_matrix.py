"""GPU-PREVIEW-MATRIX-PRODUCER-1: the preview matrix producer proves rows from presentations and refuses the rest.

Clip fixtures are synthetic MLV *headers* (MLVI + RAWI + RAWC + an empty VIDF), written under a temporary directory
with a neutral extension; no footage is read or written. The content check runs against a fixture-scoped table, the
same way tools/repo_hygiene/test_verify_consented_footage.py exercises it. Tests named for an adversary id (A1..A21,
pass review-adversary-GPU-PREVIEW-MATRIX-PRODUCER-1-r1-c41ec78e) feed that finding's input.
"""
from __future__ import annotations

import contextlib
import copy
import hashlib
import io
import json
import os
import re
import struct
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools.repo_hygiene import gpu_preview_matrix as gpm

ROOT = Path(__file__).resolve().parents[2]
SOURCE = "9e08bee9a7bdd256974464e5ca98c40ac58872f6"
EXE = "a" * 64
DLL = "b" * 64
BINDING = {"source": SOURCE, "host": "bachelor", "exe": EXE, "dll": DLL, "archive": "d" * 64,
           "release_manifest": "e" * 64, "cuda_manifest": "f" * 64}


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

def header_bytes(width, height, bx, sx, by, sy, guid, rawi_size=180, frames=100):
    mlvi = bytearray(52)
    mlvi[0:4] = b"MLVI"
    struct.pack_into("<I", mlvi, 4, 52)
    mlvi[8:16] = b"v2.0\0\0\0\0"
    struct.pack_into("<Q", mlvi, 16, guid)
    struct.pack_into("<I", mlvi, 36, frames)
    rawi = bytearray(180)
    rawi[0:4] = b"RAWI"
    struct.pack_into("<I", rawi, 4, rawi_size)
    struct.pack_into("<HH", rawi, 16, width, height)
    rawc = bytearray(32)
    rawc[0:4] = b"RAWC"
    struct.pack_into("<I", rawc, 4, 32)
    struct.pack_into("<BBBB", rawc, 24, bx, sx, by, sy)
    vidf = bytearray(32)
    vidf[0:4] = b"VIDF"
    struct.pack_into("<I", vidf, 4, 32)
    return bytes(mlvi + rawi + rawc + vidf)


def clip_info(data, clip_id, slot):
    """What verified_clip derives from a one-part clip: the header fields, and the token over the verified content."""
    token = gpm.clip_token([(len(data), hashlib.sha256(data).hexdigest())])
    return dict(gpm.parse_clip_header(data), token=token, clip_id=clip_id, slot=slot)


CLIP_A_BYTES = header_bytes(1920, 1080, 1, 0, 1, 0, 0x1243)
CLIP_B_BYTES = header_bytes(1736, 976, 3, 0, 1, 4, 0x1456)   # sampling 3x5: aspect 5/3, displayed 1736x1627
CLIPS = {"A": clip_info(CLIP_A_BYTES, "M16-1243", "A"), "B": clip_info(CLIP_B_BYTES, "M16-1456", "B")}
A, B = CLIPS["A"]["token"], CLIPS["B"]["token"]
FOOTAGE_TABLE = {"clips": {
    "M16-1243": ((len(CLIP_A_BYTES), hashlib.sha256(CLIP_A_BYTES).hexdigest(), ""),),
    "M16-1456": ((len(CLIP_B_BYTES), hashlib.sha256(CLIP_B_BYTES).hexdigest(), ""),),
}}


def nonce_for(name):
    return hashlib.sha256(("nonce:" + name).encode()).hexdigest()[:32]


def pixels(clip, frame, actual):
    return hashlib.sha256(f"{clip}:{frame}:{actual}".encode()).hexdigest()


class Session:
    """An honest emitter: render() writes the stream and its end-record digest under the issued nonce."""

    def __init__(self, scale, pid, name):
        self.name, self.scale = name, scale
        self.head = {"schema": gpm.SCHEMA, "kind": "session", "source": SOURCE, "exe_sha256": EXE,
                     "dll_sha256": DLL, "host": "bachelor", "pid": pid, "requested_scale": scale, "loop": False,
                     "clips": {"A": A, "B": B}, "nonce": nonce_for(name)}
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

    def present(self, clip, frame, actual=None, backend="cuda", reason=None, route="readback",
                basis="presented_video_pixels"):
        actual = self.scale if actual is None else actual
        if reason is None:
            reason = gpm.DECLARED_CLAMP if actual != self.scale else ""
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

    def render(self, nonce=None):
        body = "".join(json.dumps(r) + "\n" for r in [self.head] + self.events[:-1]).encode()
        nonce = self.head["nonce"] if nonce is None else nonce
        prefix = json.dumps(self.events[-1], separators=(",", ":"))[:-1].encode()
        digest = hashlib.sha256(gpm.STREAM_DOMAIN + nonce.encode() + b"\0" + body + prefix).hexdigest()
        return body + prefix + b',"stream_sha256":"' + digest.encode() + b'"}\n'

    def parsed(self):
        return gpm.parse_session(self.name, self.render())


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


def nonces(world):
    return {s.name: nonce_for(s.name) for s in world}


def assemble(world, binding=BINDING, other_claims=()):
    return gpm.assemble([s.parsed() for s in world], binding, "bachelor", CLIPS, nonces(world), other_claims)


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


def insert_after(session, anchor, record):
    session.events.insert(session.events.index(anchor) + 1, record)
    renumber(session)


class DisplayDimensionTests(unittest.TestCase):
    def test_aspect_rule_matches_getMlvAspectRatio_and_stretch_policy(self):
        self.assertEqual(gpm.display_dims(1920, 1080, 0.0), (1920, 1080))
        self.assertEqual(gpm.display_dims(1920, 1080, 1.0), (1920, 1080))
        aspect = gpm.mlv_aspect_ratio({"binning_x": 3, "skipping_x": 0, "binning_y": 1, "skipping_y": 4})
        self.assertEqual(gpm.display_dims(1736, 976, aspect), (1736, 1627))   # lround(976 * 1.6667)
        aspect = gpm.mlv_aspect_ratio({"binning_x": 1, "skipping_x": 0, "binning_y": 3, "skipping_y": 0})
        self.assertEqual(gpm.display_dims(1280, 720, aspect), (1280, 2160))
        self.assertEqual(gpm.mlv_aspect_ratio(None), 0.0)

    def test_A21_one_third_vertical_is_shown_as_horizontal_x3(self):
        aspect = gpm.mlv_aspect_ratio({"binning_x": 3, "skipping_x": 0, "binning_y": 1, "skipping_y": 0})
        self.assertEqual(gpm.display_dims(1920, 1080, aspect), (5760, 1080))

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
        self.assertEqual(clip_info(CLIP_A_BYTES, "M16-1243", "A")["token"], A)
        with self.assertRaises(gpm.Refusal):
            gpm.parse_clip_header(b"RIFF" + b"\0" * 60)

    def test_A20_fields_are_read_inside_their_declared_blocks(self):
        with self.assertRaises(gpm.Refusal) as ctx:
            gpm.parse_clip_header(header_bytes(1920, 1080, 1, 0, 1, 0, 1, rawi_size=16))
        self.assertEqual(ctx.exception.code, "BAD_CLIP")
        overrun = bytearray(CLIP_A_BYTES)
        struct.pack_into("<I", overrun, 52 + 180 + 4, 4096)      # RAWC claims more than the prefix holds
        with self.assertRaises(gpm.Refusal):
            gpm.parse_clip_header(bytes(overrun))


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

    def test_texture_route_lead_in_stays_native_before_the_pause(self):
        world = good_world()
        for p in presents(find(world, "main-s2.jsonl"), "pause"):
            p["route"] = gpm.NO_READBACK_ROUTE
            p["digest"]["basis"] = gpm.NO_READBACK_BASIS
        rows, refusals = assemble(world)
        self.assertEqual(refusals, [])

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
    def refused(self, world, code, scale=None, mode=None, binding=BINDING):
        rows, refusals = assemble(world, binding)
        hits = [r for r in refusals if r["code"] == code and (scale is None or r.get("scale") == scale)
                and (mode is None or r.get("mode") == mode)]
        self.assertTrue(hits, f"expected {code} for {mode} s{scale}, got {refusals}")
        if scale is not None:
            self.assertNotIn((scale, mode), {(r["scale"], r["mode"]) for r in rows})
        self.assertLess(len(rows), 24)
        return rows, refusals

    def parse_refused(self, raw, code="BAD_EVIDENCE", name="main-s1.jsonl"):
        with self.assertRaises(gpm.Refusal) as ctx:
            gpm.parse_session(name, raw)
        self.assertEqual(ctx.exception.code, code)

    # ---- A1 replay under a new binding, A2 incomplete binding
    def test_A1_streams_replayed_under_new_headers_do_not_verify(self):
        world = good_world()
        new = dict(BINDING, source="1" * 40, exe="2" * 64, dll="3" * 64)
        parsed = []
        for s in world:
            raw = s.render()
            head = dict(s.head, source=new["source"], exe_sha256=new["exe"], dll_sha256=new["dll"])
            first, rest = raw.split(b"\n", 1)
            parsed.append(gpm.parse_session(s.name, (json.dumps(head) + "\n").encode() + rest))
        rows, refusals = gpm.assemble(parsed, new, "bachelor", CLIPS, nonces(world))
        self.assertEqual(rows, [])
        self.assertTrue(all(r["code"] in ("STALE_EVIDENCE", "MISSING") for r in refusals), refusals)

    def test_A1_streams_recorded_under_an_earlier_nonce_do_not_verify(self):
        world = good_world()
        parsed = [gpm.parse_session(s.name, s.render()) for s in world]
        fresh = {s.name: hashlib.sha256(("fresh:" + s.name).encode()).hexdigest()[:32] for s in world}
        rows, refusals = gpm.assemble(parsed, BINDING, "bachelor", CLIPS, fresh)
        self.assertEqual(rows, [])
        self.assertIn("STALE_EVIDENCE", {r["code"] for r in refusals})
        rows, refusals = gpm.assemble(parsed, BINDING, "bachelor", CLIPS, {})
        self.assertIn("UNCHALLENGED", {r["code"] for r in refusals})

    def test_A1_venue_variant(self):
        world = good_world()
        for s in world:
            s.head["host"] = "ultra-magnus"
        rows, refusals = gpm.assemble([s.parsed() for s in world], dict(BINDING, host="ultra-magnus"), "bachelor",
                                      CLIPS, nonces(world))
        self.assertEqual(rows, [])
        self.assertIn("WRONG_HOST", {r["code"] for r in refusals})

    def test_A2_missing_binary_hashes(self):
        world = good_world()
        s = find(world, "main-s1.jsonl")
        del s.head["exe_sha256"]
        self.parse_refused(s.render())
        with tempfile.TemporaryDirectory() as t:
            req = Path(t)
            (req / "request.json").write_text(json.dumps({"source": SOURCE, "host": "bachelor"}))
            (req / "binding.json").write_text(json.dumps({"source": SOURCE, "host": "bachelor", "exe": None,
                                                          "dll": None}))
            with self.assertRaises(gpm.Refusal) as ctx:
                gpm.load_binding(req)
            self.assertEqual(ctx.exception.code, "UNBOUND_BINARY")

    # ---- pass 2 (review-adversary-GPU-PREVIEW-MATRIX-PRODUCER-1-r1-a611328a)
    def test_P2_A2_the_end_record_counters_are_covered_by_the_stream_digest(self):
        for key in ("processing_readbacks", "capture_readbacks"):
            world = good_world()
            n = find(world, "noreadback-s1.jsonl")
            n.events[-1][key] = 1
            raw = n.render()
            forged = raw.replace(f'"{key}":1'.encode(), f'"{key}":0'.encode())
            self.assertNotEqual(raw, forged)
            parsed = [s.parsed() for s in world if s is not n] + [gpm.parse_session(n.name, forged)]
            rows, refusals = gpm.assemble(parsed, BINDING, "bachelor", CLIPS, nonces(world))
            self.assertIn("STALE_EVIDENCE", {r["code"] for r in refusals})
            self.assertNotIn((1, "no-readback"), {(r["scale"], r["mode"]) for r in rows})

    def test_P2_A2_the_digest_must_close_the_end_record(self):
        raw = find(good_world(), "main-s1.jsonl").render()
        head, end = raw[:-1].rsplit(b"\n", 1)
        reordered = json.loads(end)
        moved = {"stream_sha256": reordered.pop("stream_sha256"), **reordered}
        self.parse_refused(head + b"\n" + json.dumps(moved, separators=(",", ":")).encode() + b"\n")

    def test_P2_A9_a_texture_route_frame_needs_an_on_device_digest(self):
        world = good_world()
        for p in presents(find(world, "main-s2.jsonl"), "pause"):
            p["route"] = gpm.NO_READBACK_ROUTE                  # basis stays presented_video_pixels
        self.refused(world, "SUBSTITUTE_IMAGE")
        world = good_world()
        presents(find(world, "main-s1.jsonl"), "cold")[0]["digest"]["basis"] = gpm.NO_READBACK_BASIS
        self.refused(world, "SUBSTITUTE_IMAGE")                 # a host-presented frame is digested on the host

    def test_P2_A10_frames_beyond_the_consented_clip_are_refused(self):
        world = good_world()
        b = presents(find(world, "main-s1.jsonl"), "aba")[1]
        b["frame"], b["digest"]["sha256"] = 4294967295, pixels(B, 4294967295, 1)
        self.refused(world, "BAD_EVIDENCE")
        world = good_world()
        m = find(world, "main-s1.jsonl")
        next(e for e in m.events if e["kind"] == "seek")["target_frame"] = CLIPS["A"]["frames"]
        presents(m, "seek")[0]["frame"] = CLIPS["A"]["frames"]
        self.refused(world, "BAD_EVIDENCE")

    def test_P2_A11_a_phase_before_the_initial_clip_open(self):
        world = good_world()
        n = find(world, "noreadback-s1.jsonl")
        opener = n.events.pop(0)
        n.events.insert(0, {"kind": "phase", "phase": "aba", "processing_readbacks": 0, "capture_readbacks": 0})
        n.events.insert(1, opener)
        renumber(n)
        rows, refusals = assemble(world)
        self.assertNotIn((1, "no-readback"), {(r["scale"], r["mode"]) for r in rows})
        self.assertIn("BAD_EVIDENCE", {r["code"] for r in refusals})

    def test_P2_advisory_A15_a_clip_without_RAWC_and_a_long_first_frame(self):
        data = bytearray(CLIP_A_BYTES[:52 + 180])
        vidf = bytearray(32)
        vidf[0:4] = b"VIDF"
        struct.pack_into("<I", vidf, 4, 2097152)
        info = gpm.parse_clip_header(bytes(data + vidf))
        self.assertEqual((info["display_width"], info["display_height"]), (1920, 1080))

    def test_P2_advisory_A16_nan_and_infinity_are_refused(self):
        for constant in (b"NaN", b"Infinity", b"-Infinity"):
            raw = find(good_world(), "main-s1.jsonl").render()
            self.parse_refused(raw.replace(b'"seq": 3', b'"extra": ' + constant + b', "seq": 3', 1))

    # ---- A3 consent line
    def test_A3_owner_line_must_be_exactly_this_venue_and_clip(self):
        for line in ("CLIP ultramagnus: M16-12430", "CLIP ultramagnus: M16-1243", "CLIP bachelor: M16-12430",
                     "clip bachelor: M16-1243"):
            forged = {"schema": gpm.CONSENT_SCHEMA, "records": [{"venue": "bachelor", "clipId": "M16-1243",
                                                                 "ownerLine": line,
                                   "ownerLineSha256": hashlib.sha256(line.encode()).hexdigest(),
                                   "recordedUtc": "2026-10-01T22:20:00Z", "recordedBy": "owner"}]}
            with self.assertRaises(gpm.Refusal, msg=line):
                gpm.require_consent(forged, "bachelor", "M16-1243")
        line = "CLIP ultramagnus: M16-1243"
        ok = {"schema": gpm.CONSENT_SCHEMA, "records": [{"venue": "ultra-magnus", "clipId": "M16-1243",
                                                         "ownerLine": line,
                           "ownerLineSha256": hashlib.sha256(line.encode()).hexdigest(),
                           "recordedUtc": "2026-10-01T22:20:00Z", "recordedBy": "owner"}]}
        gpm.require_consent(ok, "ultra-magnus", "M16-1243")

    def test_only_the_two_consented_clips(self):
        registry = gpm.committed_consent(ROOT)
        for host in gpm.HOSTS:
            for clip in gpm.CONSENTED_CLIPS:
                gpm.require_consent(registry, host, clip)
        with self.assertRaises(gpm.Refusal) as ctx:
            gpm.require_consent(registry, "bachelor", "M16-1457")
        self.assertEqual(ctx.exception.code, "CLIP_NOT_APPROVED")

    # ---- A4 git environment
    def test_A4_git_read_ignores_trace_and_repository_selectors(self):
        with tempfile.TemporaryDirectory() as t:
            trace = Path(t) / "approved" / "bachelor" / "preview-reference.json"
            trace.parent.mkdir(parents=True)
            with mock.patch.dict(os.environ, {"GIT_TRACE": str(trace), "GIT_TRACE2_EVENT": str(trace),
                                              "GIT_DIR": str(Path(t) / "nowhere")}):
                gpm.committed_consent(ROOT)
            self.assertFalse(trace.exists())

    # ---- A5 header bytes are the consented bytes
    def test_A5_header_comes_from_the_hashed_bytes(self):
        with tempfile.TemporaryDirectory() as t:
            part = Path(t) / "a.bin"
            part.write_bytes(CLIP_A_BYTES)
            swapped = bytearray(CLIP_A_BYTES)
            struct.pack_into("<H", swapped, 52 + 16, 1280)          # same MLVI, other RAWI width
            real = gpm._gates_module()

            class Swapping:
                load_consent_table = staticmethod(real.load_consent_table)

                @staticmethod
                def verify(clip_id, paths, table=None):
                    result = real.verify(clip_id, paths, table=table)
                    Path(paths[0]).write_bytes(bytes(swapped))
                    return result

            with mock.patch.object(gpm, "_gates_module", return_value=Swapping):
                with self.assertRaises(gpm.Refusal) as ctx:
                    gpm.verified_clip("M16-1243", [part], FOOTAGE_TABLE)
            self.assertEqual(ctx.exception.code, "FOOTAGE_NOT_VERIFIED")
            part.write_bytes(CLIP_A_BYTES)
            self.assertEqual(gpm.verified_clip("M16-1243", [part], FOOTAGE_TABLE)["token"], A)

    # ---- A6 seek
    def test_A6_clip_switch_inside_a_seek(self):
        world = good_world()
        m = find(world, "main-s1.jsonl")
        insert_after(m, next(e for e in m.events if e["kind"] == "seek"), {"kind": "clip_open", "token": B})
        self.refused(world, "BAD_EVIDENCE")

    def test_A6_seek_watermark_and_target_types(self):
        world = good_world()
        next(e for e in find(world, "main-s1.jsonl").events if e["kind"] == "seek")["request_serial"] = -1
        self.refused(world, "STALE_PRESENT")
        world = good_world()
        [e for e in find(world, "main-s1.jsonl").events if e["kind"] == "seek"][1]["target_frame"] = 5.0
        self.refused(world, "BAD_EVIDENCE")

    def test_stale_frame_after_seek(self):
        world = good_world()
        stale = presents(find(world, "main-s2.jsonl"), "seek")[0]
        stale["frame"] = 12
        stale["digest"]["sha256"] = pixels(A, 12, 1)       # a stale frame shows its own pixels
        self.refused(world, "STALE_PRESENT", 2, "seek")

    def test_seek_target_never_presented(self):
        world = good_world()
        m = find(world, "main-s4.jsonl")
        dropped = presents(m, "seek")[1]
        m.events = [e for e in m.events if e is not dropped]
        self.refused(world, "MISSED_PRESENT", 4, "seek")

    # ---- A7 pause
    def test_A7_clip_switch_inside_a_pause(self):
        world = good_world()
        m = find(world, "main-s1.jsonl")
        insert_after(m, next(e for e in m.events if e["kind"] == "pause"), {"kind": "clip_open", "token": B})
        self.refused(world, "BAD_EVIDENCE")

    def test_A7_lead_in_presentations_are_validated(self):
        for field, value, code in (("backend", "UNDECLARED", "SILENT_FALLBACK"), ("requested_scale", 0, "BAD_SCALE"),
                                   ("actual_scale", 99, "BAD_SCALE"), ("route", "raw_texture", "SILENT_FALLBACK")):
            world = good_world()
            presents(find(world, "main-s1.jsonl"), "pause")[0][field] = value
            self.refused(world, code)
        world = good_world()
        presents(find(world, "main-s1.jsonl"), "pause")[0]["digest"].update(basis="synthetic", width=1, height=1)
        self.refused(world, "SUBSTITUTE_IMAGE")

    def test_pause_shows_another_frame(self):
        world = good_world()
        p = presents(find(world, "main-s2.jsonl"), "pause")[2]
        p["frame"], p["digest"]["sha256"] = 22, pixels(A, 22, 1)
        self.refused(world, "STALE_PRESENT", 2, "pause")

    # ---- A8 slots
    def test_A8_swapped_slots(self):
        world = good_world()
        m = find(world, "main-s1.jsonl")
        for e in m.events:
            if e["kind"] in ("clip_open", "present"):
                key = "token" if e["kind"] == "clip_open" else "clip"
                e[key] = B if e[key] == A else A
                if e["kind"] == "present":
                    info = CLIPS["A"] if e["clip"] == A else CLIPS["B"]
                    e["digest"].update(sha256=pixels(e["clip"], e["frame"], e["actual_scale"]),
                                       width=info["display_width"], height=info["display_height"])
        self.refused(world, "BAD_EVIDENCE")

    def test_A8_undeclared_slot_map(self):
        world = good_world()
        find(world, "noreadback-s1.jsonl").head["clips"] = {"elsewhere": A}
        self.refused(world, "CROSS_CLIP")

    def test_old_clip_shown_after_switch(self):
        world = good_world()
        aba = presents(find(world, "main-s1.jsonl"), "aba")
        aba[1]["clip"], aba[1]["digest"]["sha256"] = A, pixels(A, 10, 1)
        rows, _ = self.refused(world, "CROSS_CLIP")
        self.assertFalse([r for r in rows if r["scale"] == 1 and r["mode"] != "no-readback"])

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

    # ---- A9 route scales
    def test_A9_texture_route_cannot_present_8x_or_a_reduced_still(self):
        world = good_world()
        m = find(world, "main-s8.jsonl")
        for mode in ("cold", "warm", "aba"):
            for p in presents(m, mode):
                p.update(route=gpm.NO_READBACK_ROUTE, actual_scale=8, reason="")
                p["digest"].update(basis=gpm.NO_READBACK_BASIS, sha256=pixels(p["clip"], p["frame"], 8))
        self.refused(world, "BAD_SCALE")
        world = good_world()
        for p in presents(find(world, "main-s4.jsonl"), "seek"):
            p.update(route=gpm.NO_READBACK_ROUTE, actual_scale=4, reason="")
            p["digest"].update(basis=gpm.NO_READBACK_BASIS, sha256=pixels(p["clip"], p["frame"], 4))
        self.refused(world, "BAD_SCALE")

    def test_unexpected_scale(self):
        world = good_world()
        for p in presents(find(world, "main-s4.jsonl"), "cold"):
            p["actual_scale"], p["digest"]["sha256"] = 2, pixels(A, p["frame"], 2)
        self.refused(world, "BAD_SCALE")

    def test_clamp_without_declared_reason(self):
        world = good_world()
        for p in presents(find(world, "main-s2.jsonl"), "seek"):
            p["reason"] = ""
        self.refused(world, "BAD_SCALE")

    def test_clamp_on_an_active_mode_below_8x(self):
        world = good_world()
        for p in presents(find(world, "noreadback-s2.jsonl"), "no-readback"):
            p["actual_scale"], p["reason"] = 1, gpm.DECLARED_CLAMP
            p["digest"]["sha256"] = pixels(A, p["frame"], 1)
        self.refused(world, "BAD_SCALE")

    def test_8x_no_readback_must_be_clamped(self):
        world = good_world()
        for p in presents(find(world, "noreadback-s8.jsonl"), "no-readback"):
            p["actual_scale"], p["reason"] = 8, ""
            p["digest"]["sha256"] = pixels(A, p["frame"], 8)
        self.refused(world, "BAD_SCALE")

    # ---- A10 types and domains
    def test_A10_booleans_and_floats_are_not_scales_or_sizes(self):
        cases = (("actual_scale", True, "BAD_SCALE"), ("requested_scale", 1.0, "BAD_SCALE"),
                 ("painted_serial", True, "MISSED_PRESENT"))
        for field, value, code in cases:
            world = good_world()
            for p in presents(find(world, "main-s1.jsonl"), "cold"):
                p[field] = value
            self.refused(world, code)
        world = good_world()
        presents(find(world, "main-s1.jsonl"), "cold")[0]["digest"]["width"] = 1920.0
        self.refused(world, "BAD_ASPECT")
        world = good_world()
        find(world, "main-s1.jsonl").head["pid"] = 0
        self.refused(world, "BAD_EVIDENCE")

    def test_A10_frame_numbers_are_uint32(self):
        for frame in (-1, 4294967296):
            world = good_world()
            m = find(world, "main-s1.jsonl")
            for p in presents(m, "cold") + presents(m, "warm"):
                if p["frame"] == 10:
                    p["frame"], p["digest"]["sha256"] = frame, pixels(A, frame, 1)
            self.refused(world, "BAD_EVIDENCE")

    # ---- A11 end and counters
    def test_A11_end_before_the_last_line(self):
        world = good_world()
        m = find(world, "main-s1.jsonl")
        insert_after(m, m.events[0], {"kind": "end", "processing_readbacks": 0, "capture_readbacks": 0})
        self.parse_refused(m.render())

    def test_A11_counters_cannot_reset(self):
        world = good_world()
        n = find(world, "noreadback-s1.jsonl")
        n.events[1].update(processing_readbacks=99, capture_readbacks=0)
        n.events[-1].update(processing_readbacks=99, capture_readbacks=0)
        insert_after(n, n.events[0], {"kind": "phase", "phase": "cold", "processing_readbacks": 100,
                                      "capture_readbacks": 100})
        self.refused(world, "BAD_EVIDENCE")

    # ---- A12 shapes give typed refusals
    def test_A12_malformed_records_are_typed_refusals(self):
        world = good_world()
        m = find(world, "main-s1.jsonl")
        raw = m.render().split(b"\n")
        self.parse_refused(b"\n".join(raw[:1] + [b"null"] + raw[1:]))
        self.parse_refused(b"[" + raw[0] + b"]\n" + b"\n".join(raw[1:]))
        for mutate, code in ((lambda p: p.update(digest=[1]), "BAD_DIGEST"), (lambda p: p.update(reason={}),
                                                                               "BAD_REASON")):
            world = good_world()
            mutate(presents(find(world, "main-s1.jsonl"), "cold")[0])
            self.refused(world, code)
        world = good_world()
        find(world, "main-s1.jsonl").head["clips"]["A"] = []
        self.refused(world, "CROSS_CLIP")

    # ---- A13 framing
    def test_A13_framing_and_duplicate_keys(self):
        raw = find(good_world(), "main-s1.jsonl").render()
        self.parse_refused(raw.replace(b"\n", b"\x0b")[:-1] + b"\n")
        self.parse_refused(b"\n" + raw)
        self.parse_refused(raw.replace(b'"loop": false', b'"loop": true, "loop": false', 1))
        self.parse_refused(raw[:-1])                          # truncated: no trailing LF

    # ---- A15 duplicates
    def test_A15_an_invalid_duplicate_still_voids_the_cell(self):
        world = good_world()
        dup = Session(1, 555, "main-s1-2.jsonl")
        dup.open(A)
        dup.phase("cold")
        p = dup.present(A, 10, 1)
        p["painted_serial"] = 9
        dup.end()
        self.refused(world + [dup], "DUPLICATE", 1, "cold")

    def test_duplicate_cell_is_refused_not_chosen(self):
        world = good_world()
        extra = Session(2, 777, "noreadback-s2-2.jsonl")
        extra.open(A)
        extra.phase("no-readback")
        extra.present(A, 30, 2, route=gpm.NO_READBACK_ROUTE, basis=gpm.NO_READBACK_BASIS)
        extra.end()
        self.refused(world + [extra], "DUPLICATE", 2, "no-readback")

    # ---- A16 the hash is of the parsed bytes
    def test_A16_one_read_feeds_both_the_parse_and_the_hash(self):
        raw = find(good_world(), "main-s1.jsonl").render()
        self.assertEqual(gpm.parse_session("main-s1.jsonl", raw)["sha256"], hashlib.sha256(raw).hexdigest())
        with tempfile.TemporaryDirectory() as t:
            path = Path(t) / "main-s1.jsonl"
            path.write_bytes(raw)
            reads = []
            real = gpm._read_plain

            def counting(p, *args):
                reads.append(p)
                return real(p, *args)

            with mock.patch.object(gpm, "_read_plain", counting):
                gpm.load_session(path)
            self.assertEqual(len(reads), 1)

    # ---- A17 reasons
    def test_A17_fallback_reasons_are_codes(self):
        for reason in ("  ", "C:/Footage/Private/clip.MLV"):
            world = good_world()
            m = find(world, "main-s1.jsonl")
            for p in presents(m, "cold") + presents(m, "warm"):
                p.update(backend="cpu-fallback", route="cpu", reason=reason)
            rows, refusals = self.refused(world, "SILENT_FALLBACK")
            self.assertNotIn("Footage", json.dumps(refusals))
        world = good_world()
        for p in presents(find(world, "main-s1.jsonl"), "cold"):
            del p["reason"]
        self.refused(world, "BAD_REASON")

    # ---- missed presentation, substitutes, readback, fallback, warm/cold/loop, provenance
    def test_presentation_painted_under_another_serial(self):
        world = good_world()
        presents(find(world, "main-s1.jsonl"), "cold")[1]["painted_serial"] = 1
        self.refused(world, "MISSED_PRESENT")

    def test_serial_going_backwards(self):
        world = good_world()
        p = presents(find(world, "main-s1.jsonl"), "cold")[2]
        p["serial"] = p["painted_serial"] = 1
        self.refused(world, "STALE_PRESENT")

    def test_unknown_record_kind(self):
        world = good_world()
        m = find(world, "main-s1.jsonl")
        insert_after(m, m.events[2], {"kind": "frame_drop"})
        self.refused(world, "BAD_EVIDENCE")

    def test_missing_cell(self):
        world = [s for s in good_world() if s.name != "noreadback-s4.jsonl"]
        self.refused(world, "MISSING", 4, "no-readback")

    def test_display_size_off_the_aspect_rule(self):
        world = good_world()
        presents(find(world, "main-s2.jsonl"), "aba")[1]["digest"]["height"] = 976   # B shown unstretched
        self.refused(world, "BAD_ASPECT")

    def test_window_sized_digest(self):
        world = good_world()
        presents(find(world, "main-s1.jsonl"), "seek")[0]["digest"].update(width=1280, height=720)
        self.refused(world, "BAD_ASPECT")

    def test_processing_or_capture_readback_in_no_readback_arm(self):
        for key in ("processing_readbacks", "capture_readbacks"):
            world = good_world()
            find(world, "noreadback-s1.jsonl").events[-1][key] += 1
            self.refused(world, "READBACK", 1, "no-readback")

    def test_no_readback_arm_off_the_texture_route_or_hashed_on_the_host(self):
        world = good_world()
        presents(find(world, "noreadback-s4.jsonl"), "no-readback")[0]["route"] = "readback"
        self.refused(world, "READBACK")
        world = good_world()
        presents(find(world, "noreadback-s4.jsonl"), "no-readback")[0]["digest"]["basis"] = "presented_video_pixels"
        self.refused(world, "READBACK")

    def test_no_readback_fallback(self):
        world = good_world()
        for p in presents(find(world, "noreadback-s1.jsonl"), "no-readback"):
            p.update(backend="cpu-fallback", reason="CUDA_UNAVAILABLE", route="cpu")
        self.refused(world, "SILENT_FALLBACK")

    def test_silent_backend_mix(self):
        world = good_world()
        p = presents(find(world, "main-s2.jsonl"), "cold")[1]
        p.update(backend="cpu-fallback", route="cpu", reason="CUDA_UNAVAILABLE")
        self.refused(world, "SILENT_FALLBACK", 2, "cold")

    def test_backend_claim_contradicted_by_route(self):
        world = good_world()
        presents(find(world, "main-s2.jsonl"), "cold")[0]["route"] = "cpu"
        self.refused(world, "SILENT_FALLBACK")

    def test_substitute_images_are_refused(self):
        for basis in ("window_printwindow", "synthetic", "raw_texture", "gl_window_framebuffer", None):
            world = good_world()
            presents(find(world, "main-s1.jsonl"), "seek")[0]["digest"]["basis"] = basis
            self.refused(world, "SUBSTITUTE_IMAGE")

    def test_unchanged_tail_image(self):
        world = good_world()
        cold = presents(find(world, "main-s2.jsonl"), "cold")
        cold[2]["digest"]["sha256"] = cold[1]["digest"]["sha256"]
        self.refused(world, "UNCHANGED_IMAGE")

    def test_zero_or_malformed_digest(self):
        for sha in ("0" * 64, "A" * 64, "abc"):
            world = good_world()
            presents(find(world, "noreadback-s1.jsonl"), "no-readback")[0]["digest"]["sha256"] = sha
            self.refused(world, "BAD_DIGEST")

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
        renumber(m)
        w = Session(4, 999, "main-s4-2.jsonl")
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
        insert_after(m, m.events[4], {"kind": "loop"})
        self.refused(world, "LOOPING")

    def test_cold_must_open_a_fresh_process(self):
        world = good_world()
        m = find(world, "main-s1.jsonl")
        insert_after(m, m.events[0], {"kind": "phase", "phase": "pause", "processing_readbacks": 0,
                                      "capture_readbacks": 0})
        self.refused(world, "NOT_COLD", 1, "cold")

    def test_unbound_binaries_and_wrong_host(self):
        world = good_world()
        find(world, "main-s1.jsonl").head["exe_sha256"] = "c" * 64
        self.refused(world, "UNBOUND_BINARY")
        world = good_world()
        find(world, "main-s1.jsonl").head["host"] = "ultra-magnus"
        self.refused(world, "WRONG_HOST")


class CommandLineTests(unittest.TestCase):
    def setup_request(self, tmp, world=None):
        req = tmp / "request"
        req.mkdir()
        (req / "request.json").write_text(json.dumps({"source": SOURCE, "host": "bachelor", "attempt": 1,
                                                      "cases": ["preview"]}))
        (req / "binding.json").write_text(json.dumps(BINDING))
        ev = tmp / "evidence"
        ev.mkdir()
        world = good_world() if world is None else world
        self.challenge(req, ev, world)
        for s in world:
            (ev / s.name).write_bytes(s.render())
        (tmp / "a.bin").write_bytes(CLIP_A_BYTES)
        (tmp / "b.bin").write_bytes(CLIP_B_BYTES)
        return req, ev

    @staticmethod
    def challenge(req, ev, world):
        request_sha = hashlib.sha256((req / "request.json").read_bytes()).hexdigest()
        binding_sha = hashlib.sha256((req / "binding.json").read_bytes()).hexdigest()
        for s in world:
            (ev / (s.name + gpm.CHALLENGE_SUFFIX)).write_text(json.dumps({
                "schema": gpm.CHALLENGE_SCHEMA, "session": s.name, "nonce": nonce_for(s.name),
                "request_sha256": request_sha, "binding_sha256": binding_sha,
                "request_dir_sha256": gpm.request_instance(req)}))

    def argv(self, tmp, req, ev, out, b_id="M16-1456"):
        return ["assemble", "--request", str(req), "--evidence", str(ev), "--clip", f"A=M16-1243={tmp / 'a.bin'}",
                "--clip", f"B={b_id}={tmp / 'b.bin'}", "--out", str(out)]

    def run_quiet(self, argv):
        err = io.StringIO()
        with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
            code = gpm.main(argv, FOOTAGE_TABLE)
        return code, err.getvalue()

    def test_end_to_end(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            out = tmp / "out" / "preview-matrix.json"
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 0)
            doc = json.loads(out.read_text())
            self.assertEqual((doc["status"], doc["running"], len(doc["preview"])), ("measured", False, 24))
            self.assertEqual(doc["clips"]["B"]["clip_id"], "M16-1456")
            self.assertNotIn(t.replace("\\", "\\\\"), out.read_text())   # no venue path leaves the venue
            check_preview(doc["preview"], pin_from(doc["preview"]))

    def test_challenge_issues_once_and_never_after_a_result(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp, world=[])
            base = ["challenge", "--request", str(req), "--evidence", str(ev), "--session", "main-s1.jsonl"]
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(gpm.main(base), 0)
            nonce = out.getvalue().strip()
            self.assertRegex(nonce, r"^[0-9a-f]{32}$")
            doc = json.loads((ev / ("main-s1.jsonl" + gpm.CHALLENGE_SUFFIX)).read_text())
            self.assertEqual(doc["nonce"], nonce)
            self.assertEqual(self.run_quiet(base)[0], 1)                        # never re-issued
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(gpm.main(base[:-1] + ["main-s2.jsonl"]), 0)    # a second session, no lost update
            self.assertTrue((ev / ("main-s1.jsonl" + gpm.CHALLENGE_SUFFIX)).exists())
            (req / "result.json").write_text("{}")
            self.assertEqual(self.run_quiet(base[:-1] + ["main-s4.jsonl"])[0], 1)

    def test_P2_A3_a_result_that_appears_while_issuing_withdraws_the_challenge(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp, world=[])
            real_open = os.open

            def racing_open(path, flags, mode=0o777):
                fd = real_open(path, flags, mode)
                (req / "result.json").write_text("{}")
                return fd

            with mock.patch.object(gpm.os, "open", racing_open):
                with self.assertRaises(gpm.Refusal) as ctx:
                    gpm.issue_challenge(req, ev, "main-s1.jsonl")
            self.assertEqual(ctx.exception.code, "LATE_CHALLENGE")
            self.assertFalse((ev / ("main-s1.jsonl" + gpm.CHALLENGE_SUFFIX)).exists())

    def test_P2_A1_streams_from_attempt_1_do_not_verify_for_attempt_2(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            out = tmp / "out.json"
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 0)
            (req / "request.json").write_text(json.dumps({"source": SOURCE, "host": "bachelor", "attempt": 2,
                                                          "cases": ["preview"]}))
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 1)
            doc = json.loads(out.read_text())
            self.assertEqual(doc["preview"], [])
            # the challenge's own reason is reported (r2 pass-4 A10), not a generic UNCHALLENGED
            self.assertIn("STALE_EVIDENCE", {r["code"] for r in doc["refusals"]})

    def test_P2_A5_malformed_claims_publish_a_typed_refusal(self):
        for field in ("phase", "requested_scale"):
            with tempfile.TemporaryDirectory() as t:
                tmp = Path(t)
                world = good_world()
                m = find(world, "main-s1.jsonl")
                if field == "phase":
                    m.events[1]["phase"] = []
                else:
                    m.head["requested_scale"] = {}
                req, ev = self.setup_request(tmp, world)
                out = tmp / "out.json"
                out.write_text('{"status": "measured"}')
                self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 1)
                doc = json.loads(out.read_text())
                self.assertEqual(doc["status"], "partial")
                self.assertNotIn((1, "cold"), {(r["scale"], r["mode"]) for r in doc["preview"]})

    def test_P2_A6_a_truncated_duplicate_still_voids_its_cell(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            dup = Session(1, 555, "main-s1-2.jsonl")
            dup.open(A)
            dup.phase("cold")
            dup.present(A, 10, 1)
            dup.end()
            req, ev = self.setup_request(tmp, good_world() + [dup])
            raw = (ev / "main-s1-2.jsonl").read_bytes().split(b"\n")
            (ev / "main-s1-2.jsonl").write_bytes(b"\n".join(raw[:-2]) + b"\n")   # drop the end line, keep the LF
            out = tmp / "out.json"
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 1)
            doc = json.loads(out.read_text())
            self.assertNotIn((1, "cold"), {(r["scale"], r["mode"]) for r in doc["preview"]})
            self.assertIn("DUPLICATE", {r["code"] for r in doc["refusals"]})

    def test_P2_A7_a_refused_rerun_replaces_the_measured_output(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            out = tmp / "private" / "matrix.json"
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 0)
            appr = tmp / "approved" / "sessions"
            appr.mkdir(parents=True)
            self.assertEqual(self.run_quiet(self.argv(tmp, req, appr, out))[0], 1)
            self.assertEqual(json.loads(out.read_text())["status"], "refused")
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 0)
            with mock.patch.object(gpm.os, "unlink", side_effect=PermissionError(13, "locked")):
                code, err = self.run_quiet(self.argv(tmp, req, ev, out))
            self.assertEqual(code, 1)
            self.assertIn("OUTPUT_LOCKED", err)

    def test_P2_A8_no_caller_chosen_repository_and_a_strict_registry(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            with self.assertRaises(SystemExit):
                with contextlib.redirect_stderr(io.StringIO()):
                    gpm.main(self.argv(tmp, req, ev, tmp / "o.json") + ["--repo", str(tmp)], FOOTAGE_TABLE)
        registry = gpm.committed_consent(ROOT)
        rec = next(r for r in registry["records"] if r["venue"] == "bachelor" and r["clipId"] == "M16-1243")
        for forged in ({"schema": "unreviewed", "records": [rec]},
                       {"schema": gpm.CONSENT_SCHEMA, "records": [dict(rec, recordedUtc=None)]}):
            with self.assertRaises(gpm.Refusal):
                gpm.require_consent(forged, "bachelor", "M16-1243")

    def test_P2_A12_the_output_never_replaces_an_input(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            before = (req / "binding.json").read_bytes()
            for out in (req / "binding.json", req / "request.json", ev / "main-s1.jsonl",
                        ev / ("main-s1.jsonl" + gpm.CHALLENGE_SUFFIX), tmp / "a.bin", ev / "new.json"):
                original = out.read_bytes() if out.exists() else None
                self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 1)
                self.assertEqual(out.read_bytes() if out.exists() else None, original)
            self.assertEqual((req / "binding.json").read_bytes(), before)

    def test_P2_A13_refusals_never_echo_names_or_free_text(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            world = good_world()
            for name in ("main-s1-2.jsonl", "main-s1-3.jsonl"):
                s = Session(1, 600, name)
                s.open(A)
                s.phase("cold")
                s.events[-1]["phase"] = "C:\\Private\\client-notes"
                s.end()
                world.append(s)
            req, ev = self.setup_request(tmp, world)
            (ev / "Private Client Name.jsonl").write_text("{}\n")
            out = tmp / "out.json"
            code, err = self.run_quiet(self.argv(tmp, req, ev, out))
            self.assertEqual(code, 1)
            text = out.read_text() + err
            self.assertNotIn("Private", text)
            self.assertNotIn("client-notes", text)

    def test_P2_A14_request_and_binding_are_read_once(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, _ = self.setup_request(tmp, world=[])
            reads = []
            real = gpm._read_plain

            def counting(p, *args):
                reads.append(p.name)
                return real(p, *args)

            with mock.patch.object(gpm, "_read_plain", counting):
                _, _, request_sha, binding_sha = gpm.load_binding(req)
            self.assertEqual(sorted(reads), ["binding.json", "request.json"])
            self.assertEqual(binding_sha, hashlib.sha256((req / "binding.json").read_bytes()).hexdigest())
            self.assertEqual(request_sha, hashlib.sha256((req / "request.json").read_bytes()).hexdigest())

    def test_P2_A4_challenge_refuses_an_approved_request_and_linked_evidence_is_not_read(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            appr = tmp / "approved" / "request"
            appr.mkdir(parents=True)
            with self.assertRaises(gpm.Refusal) as ctx:
                gpm.issue_challenge(appr, tmp / "ev", "main-s1.jsonl")
            self.assertEqual(ctx.exception.code, "SELF_SIGNED")
            req, ev = self.setup_request(tmp)
            target = tmp / "approved" / "main-s1.jsonl"
            target.write_bytes((ev / "main-s1.jsonl").read_bytes())
            (ev / "main-s1.jsonl").unlink()
            try:
                (ev / "main-s1.jsonl").symlink_to(target)
            except OSError:
                self.skipTest("this host cannot create symbolic links")
            out = tmp / "out.json"
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 1)
            doc = json.loads(out.read_text())
            self.assertNotIn((1, "cold"), {(r["scale"], r["mode"]) for r in doc["preview"]})

    def test_A14_a_rerun_replaces_the_earlier_result(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            out = tmp / "out" / "preview-matrix.json"
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 0)
            raw = (ev / "noreadback-s8.jsonl").read_bytes().split(b"\n")
            (ev / "noreadback-s8.jsonl").write_bytes(b"\n".join(raw[:-2]) + b"\n")   # drop the end record
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 1)
            doc = json.loads(out.read_text())
            self.assertEqual((doc["status"], len(doc["preview"])), ("partial", 23))
            (ev / "noreadback-s8.jsonl").unlink()
            (ev / "noreadback-s8.jsonl").mkdir()                                       # unreadable as a file
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 1)
            doc = json.loads(out.read_text())
            # a session that cannot be read may claim any cell, so every cell is void (P2-A6 strictness)
            self.assertEqual((doc["status"], doc["preview"]), ("partial", []))
            self.assertIn("noreadback-s8.jsonl", {r.get("session") for r in doc["refusals"]})
            (req / "binding.json").write_text("[]")
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 1)
            doc = json.loads(out.read_text())
            self.assertEqual((doc["status"], doc["preview"]), ("refused", []))
            (req / "binding.json").write_text(json.dumps(BINDING))
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 1)
            with mock.patch.object(gpm, "committed_consent",
                                   side_effect=gpm.subprocess.CalledProcessError(128, "git")):
                out.write_text('{"status": "measured"}')
                self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 1)
            self.assertEqual(json.loads(out.read_text())["status"], "refused")

    def test_A18_A19_never_reads_or_writes_approved_and_stages_privately(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, tmp / "approved" / "m.json"))[0], 1)
            self.assertFalse((tmp / "approved").exists())
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, tmp / "x" / "preview-reference.json"))[0], 1)
            appr = tmp / "stage" / "approved" / "bachelor"
            appr.mkdir(parents=True)
            self.assertEqual(self.run_quiet(self.argv(tmp, req, appr, tmp / "o.json"))[0], 1)
            refused = json.loads((tmp / "o.json").read_text())
            self.assertEqual((refused["status"], refused["preview"]), ("refused", []))
            ref = appr / "preview-reference.json"
            ref.write_text("REFERENCE")
            scratch = tmp / "scratch"
            scratch.mkdir()
            try:
                os.link(ref, scratch / "matrix.tmp")
            except OSError:
                (scratch / "matrix.tmp").write_text("REFERENCE")
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, scratch / "matrix.json"))[0], 0)
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, scratch / "matrix.txt"))[0], 0)
            self.assertEqual(ref.read_text(), "REFERENCE")
            self.assertEqual((scratch / "matrix.tmp").read_text(), "REFERENCE")
            # no staging file is left; each output keeps its <output>.lock beside it (an OS lock, released on exit)
            self.assertEqual(sorted(p.name for p in scratch.iterdir()),
                             ["matrix.json", "matrix.json.lock", "matrix.tmp", "matrix.txt", "matrix.txt.lock"])
            try:
                (scratch / "alias.json").symlink_to(tmp / "elsewhere.json")
            except OSError:
                return
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, scratch / "alias.json"))[0], 1)

    def test_unapproved_clip_id_or_unverified_footage(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            out = tmp / "o.json"
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out, "M16-1457"))[0], 1)
            self.assertEqual(json.loads(out.read_text())["status"], "refused")
            (tmp / "b.bin").write_bytes(CLIP_B_BYTES + b"x")   # content no longer the consented bytes
            self.assertEqual(self.run_quiet(self.argv(tmp, req, ev, out))[0], 1)
            self.assertEqual(json.loads(out.read_text())["preview"], [])

    def test_missing_part_never_prints_its_path(self):
        with tempfile.TemporaryDirectory() as t:
            tmp = Path(t)
            req, ev = self.setup_request(tmp)
            argv = self.argv(tmp, req, ev, tmp / "o.json")
            argv[argv.index(f"A=M16-1243={tmp / 'a.bin'}")] = f"A=M16-1243={tmp / 'secret-name.bin'}"
            code, err = self.run_quiet(argv)
            self.assertEqual(code, 1)
            self.assertNotIn("secret-name", err)
            self.assertNotIn(t, err)
            self.assertNotIn("secret-name", (tmp / "o.json").read_text())


if __name__ == "__main__":
    unittest.main()
