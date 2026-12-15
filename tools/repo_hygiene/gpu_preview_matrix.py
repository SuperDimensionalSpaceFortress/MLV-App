#!/usr/bin/env python3
"""Assemble the GPU preview matrix (gpu-evidence step 4) from per-presentation evidence -- GPU-PREVIEW-MATRIX-PRODUCER-1.

The pinned scanner's ``check_preview`` (tools/factory/gpu_evidence.py, deployed version a808d558) wants one row per
requested scale 1/2/4/8 and mode cold/warm/seek/pause/aba/no-readback: 24 rows per venue. This module is the producer
side of that contract. It never measures anything itself: it reads the JSONL evidence an opt-in production playback
session writes (schema ``mlvapp.preview-presentation-evidence.v1``, docs/gpu-preview-matrix-producer.md), proves each
row from the presentation records, and writes the rows. Every rule below refuses; nothing is inferred or defaulted.

What a row binds, per presentation: the presented serial (painted on screen, never a superseded or offscreen one), the
original frame number (bounded by the consented clip's own frame count), the pseudonymous clip token (sha256 of the
clip's MLVI header block, recomputed here from bytes whose sha256 matched the frozen consent table), the actual
presented scale, the backend, route and fallback/clamp reason, the scoped processing and capture readback counters, and
a digest of the displayed video pixels at the display size that RAWI x getMlvAspectRatio implies (recomputed here from
the clip's own RAWI/RAWC, independently of the app).

Freshness: ``challenge`` creates, once, a per-session challenge file holding a random nonce and the sha256 of the exact
request.json and binding.json bytes it was issued for. The session echoes the nonce, and its end record carries the
sha256 of every stream byte but the digest itself, under that nonce. A stream recorded for another request, attempt or
binding does not verify. This is freshness and integrity, not a signature: the trust boundary is the booked venue.

Refused on sight: a digest basis other than the displayed video pixels for its route (window/PrintWindow/framebuffer
grabs, synthetic images, raw or recon textures); the same digest on two different frame identities (an unchanged tail
image); a stale or cross-clip presentation after a seek or a clip switch; a presentation not painted under its own
serial; display dims that do not follow the aspect rule; a scale the route cannot deliver or an undeclared clamp; a
silent backend mix; any readback in the no-readback arm; a looping session; evidence not bound to the request's binaries
and challenge; a clip that is not one of the two owner-consented ids. It never writes a reference, never reads or writes
under an ``approved`` directory, and never overwrites one of its inputs: a measurement cannot sign its own golden.

Exit codes: 0 all 24 rows proven; 1 refused or partial (the output, when it can be written, lists every refusal);
2 usage error.
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import math
import os
import re
import secrets
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

SCHEMA = "mlvapp.preview-presentation-evidence.v1"
OUTPUT_SCHEMA = "mlvapp.preview-matrix.v1"
CHALLENGE_SCHEMA = "mlvapp.preview-challenge.v1"
CHALLENGE_SUFFIX = ".challenge.json"
STREAM_DOMAIN = b"mlvapp.preview-stream.v1\0"
SCALES = (1, 2, 4, 8)
MODES = ("cold", "warm", "seek", "pause", "aba", "no-readback")
ALL_CELLS = frozenset((s, m) for s in SCALES for m in MODES)
HOSTS = ("bachelor", "ultra-magnus")
CONSENTED_CLIPS = ("M16-1243", "M16-1456")
SLOTS = ("A", "B")
REPO = Path(__file__).resolve().parents[2]
CONSENT_PATH = "tools/profiling/dual-venue/venue-clip-consent.json"
CONSENT_SCHEMA = "mlv-app/dual-venue-clip-consent/v1"
CONSENT_RECORD_KEYS = {"venue", "clipId", "ownerLine", "ownerLineSha256", "recordedUtc", "recordedBy"}
DECLARED_CLAMP = "DECLARED_CLAMP"
# Only the displayed video pixels may be digested. "gpu_presented_digest": the presentation shader's output for the
# presented serial, digested on the GPU at display size; only the 32-byte digest leaves the device.
# "presented_video_pixels": the host image the presenter drew for that serial, at display size, with no extra readback.
ALLOWED_BASES = ("gpu_presented_digest", "presented_video_pixels")
NO_READBACK_BASIS = "gpu_presented_digest"
NO_READBACK_ROUTE = "texture_no_readback"
BACKENDS = ("cuda", "cpu-fallback")
# A CUDA presentation came from the recon texture (no readback) or from CUDA recon read back for the host presenter;
# a cpu-fallback presentation came from the CPU pipeline. Any other pairing is a backend claim the route contradicts.
ROUTES = {"cuda": (NO_READBACK_ROUTE, "readback"), "cpu-fallback": ("cpu",)}
# A texture-route frame has no host image, so only an on-device digest describes it; a host-presented frame is
# digested from the host image the presenter drew.
BASIS_FOR_ROUTE = {NO_READBACK_ROUTE: NO_READBACK_BASIS, "readback": "presented_video_pixels",
                   "cpu": "presented_video_pixels"}
EVENT_KINDS = ("clip_open", "phase", "present", "seek", "pause", "end", "loop")
# What may happen inside each phase. Anything else (a clip switch during a seek or a pause, a seek in cold...) refuses.
PHASE_KINDS = {"cold": ("present",), "warm": ("present",), "seek": ("seek", "present"), "pause": ("present", "pause"),
               "aba": ("present", "clip_open"), "no-readback": ("present",)}
HEAD_KEYS = {"schema", "kind", "source", "exe_sha256", "dll_sha256", "host", "pid", "requested_scale", "loop", "clips",
             "nonce"}
BINDING_HEX = ("exe", "dll", "archive", "release_manifest", "cuda_manifest")
HEX64 = re.compile(r"[0-9a-f]{64}")
HEX32 = re.compile(r"[0-9a-f]{32}")
SHA40 = re.compile(r"[0-9a-f]{40}")
REASON = re.compile(r"[A-Z][A-Z0-9_]{2,63}")
SESSION_NAME = re.compile(r"[a-z0-9][a-z0-9-]{0,47}\.jsonl")
SAFE = re.compile(r"[A-Za-z0-9_.:-]{0,80}")
END_LINE = re.compile(rb'(\{.*),"stream_sha256":"([0-9a-f]{64})"\}', re.S)
UINT32 = 2 ** 32 - 1

# platform/qt/StretchFactors.h and src/batch/RawAspectStretchPolicy.h, verbatim values.
_H_RATIO = (1.0, 5.0 / 4.0, 4.0 / 3.0, 3.0 / 2.0, 5.0 / 3.0, 7.0 / 4.0, 9.0 / 5.0, 2.0)
_V_RATIO = (1.0, 5.0 / 3.0, 3.0, 1.0 / 3.0)
_H_FACTOR = (1.0, 1.25, 1.3333, 1.5, 1.6667, 1.75, 1.8, 2.0)
_V_FACTOR = (1.0, 1.6667, 3.0, 0.3333)


class Refusal(ValueError):
    """A typed refusal: ``code`` is stable, the message says what was seen (never a path or unvalidated text)."""

    def __init__(self, code: str, message: str):
        super().__init__(f"{code}: {message}")
        self.code = code


def refuse(ok: bool, code: str, message: str) -> None:
    if not ok:
        raise Refusal(code, message)


def _show(value) -> str:
    """Echo a value into a refusal only when it is a plain int or a short safe token; never free text or a path."""
    if type(value) is int:
        return str(value)
    if isinstance(value, str) and SAFE.fullmatch(value):
        return repr(value)
    return f"<{type(value).__name__}>"


def _safe_name(name: str) -> str:
    return name if SESSION_NAME.fullmatch(name) else "<invalid-name>"


def _uint(value, code: str, what: str, lo: int = 0, hi: int = UINT32) -> int:
    refuse(type(value) is int and lo <= value <= hi, code, f"{what} is not an integer in [{lo}, {hi}]: {_show(value)}")
    return value


def _no_constants(name):
    raise Refusal("BAD_EVIDENCE", "NaN and Infinity are not JSON numbers")


def _no_duplicate_keys(pairs):
    keys = [k for k, _ in pairs]
    refuse(len(keys) == len(set(keys)), "BAD_EVIDENCE", "a record repeats a key")
    return dict(pairs)


def _loads(text: str):
    return json.loads(text, object_pairs_hook=_no_duplicate_keys, parse_constant=_no_constants)


# --------------------------------------------------------------------------------------------- display dimensions

def _f32(value: float) -> float:
    return struct.unpack("<f", struct.pack("<f", value))[0]


def mlv_aspect_ratio(rawc: dict | None) -> float:
    """getMlvAspectRatio (src/mlv/video_mlv.c): (binning_y+skipping_y)/(binning_x+skipping_x) as float, 0 without RAWC."""
    if not rawc:
        return 0.0
    sx = rawc["binning_x"] + rawc["skipping_x"]
    sy = rawc["binning_y"] + rawc["skipping_y"]
    if sx == 0:
        return 0.0
    return _f32(_f32(float(sy)) / _f32(float(sx)))


def stretch_for_aspect(aspect: float) -> tuple[float, float]:
    """The DISPLAY stretch the presenter applies (MainWindow getHorizontal/VerticalStretchFactor(downScale=false)) for the
    combo indices rawAspectStretchSelectionForRatio picks. The 1/3 vertical setting is shown as horizontal x3 with
    vertical 1 (MainWindow.cpp getHorizontalStretchFactor). No RAWC (0) is unstretched; an unrepresentable ratio refuses.
    MLVAPP_EXPERIMENTAL_DUALISO_SKIP_STRETCH_X3 is assumed unset: a session run with it fails the size check (closed)."""
    if aspect == 0.0:
        return 1.0, 1.0
    refuse(math.isfinite(aspect) and aspect > 0.0, "BAD_ASPECT", "aspect is not a positive finite ratio")
    best, pick = math.inf, None
    for h in range(8):
        for v in range(4):
            err = abs(math.log((_V_RATIO[v] / _H_RATIO[h]) / aspect))
            if err < best:
                best, pick = err, (h, v)
    refuse(best <= 0.0002, "BAD_ASPECT", "aspect has no stretch selection")
    h, v = pick
    if v == 3:
        return _H_FACTOR[h] * 3.0, 1.0
    return _H_FACTOR[h], _V_FACTOR[v]


def _lround(x: float) -> int:
    return int(math.floor(x + 0.5)) if x >= 0 else -int(math.floor(-x + 0.5))


def display_dims(rawi_width: int, rawi_height: int, aspect: float) -> tuple[int, int]:
    """mainWindowGpuTexturePresentDisplaySize(getMlvWidth, getMlvHeight, display stretch from getMlvAspectRatio)."""
    refuse(rawi_width > 1 and rawi_height > 1, "BAD_ASPECT", f"RAWI {rawi_width}x{rawi_height}")
    h, v = stretch_for_aspect(aspect)
    return max(1, _lround(rawi_width * h)), max(1, _lround(rawi_height * v))


# --------------------------------------------------------------------------------------------- clip header (venue)

HEADER_PREFIX = 1 << 20


def _mlvi(data: bytes) -> tuple[int, int]:
    """(MLVI block size, videoFrameCount) of one clip part."""
    refuse(len(data) >= 40 and data[:4] == b"MLVI", "BAD_CLIP", "not an MLV file")
    size = struct.unpack_from("<I", data, 4)[0]
    refuse(40 <= size <= len(data), "BAD_CLIP", "MLVI block size")
    return size, struct.unpack_from("<I", data, 36)[0]


def parse_clip_header(data: bytes) -> dict:
    """MLVI, RAWI and RAWC from the leading blocks. Every field is read inside its own declared block."""
    mlvi_size, frames = _mlvi(data)
    token = hashlib.sha256(b"mlvapp.preview-clip.v1\0" + data[:mlvi_size]).hexdigest()[:16]
    rawi = rawc = None
    off = mlvi_size
    while off + 16 <= len(data) and (rawi is None or rawc is None):
        kind = data[off:off + 4]
        if kind == b"VIDF":
            break
        size = struct.unpack_from("<I", data, off + 4)[0]
        refuse(size >= 16 and off + size <= len(data), "BAD_CLIP", "header block size outside the header prefix")
        if kind == b"RAWI":
            refuse(size >= 20, "BAD_CLIP", "RAWI block too small")
            w, h = struct.unpack_from("<HH", data, off + 16)
            rawi = {"width": w, "height": h}
        elif kind == b"RAWC":
            refuse(size >= 28, "BAD_CLIP", "RAWC block too small")
            bx, sx, by, sy = struct.unpack_from("<BBBB", data, off + 24)
            rawc = {"binning_x": bx, "skipping_x": sx, "binning_y": by, "skipping_y": sy}
        off += size
    refuse(rawi is not None, "BAD_CLIP", "no RAWI before the first frame")
    aspect = mlv_aspect_ratio(rawc)
    width, height = display_dims(rawi["width"], rawi["height"], aspect)
    return {"token": token, "rawi_width": rawi["width"], "rawi_height": rawi["height"], "aspect": aspect,
            "display_width": width, "display_height": height, "frames": frames}


def _hash_with_prefix(path: Path) -> tuple[int, str, bytes]:
    """One read of the whole file: its length, sha256 and leading bytes, all from the same stream."""
    digest, length, prefix = hashlib.sha256(), 0, bytearray()
    with open(path, "rb") as fh:
        while True:
            chunk = fh.read(1 << 20)
            if not chunk:
                break
            if len(prefix) < HEADER_PREFIX:
                prefix += chunk[:HEADER_PREFIX - len(prefix)]
            digest.update(chunk)
            length += len(chunk)
    return length, digest.hexdigest(), bytes(prefix)


def _gates_module():
    gates = Path(__file__).resolve().parents[1] / "gates"
    if str(gates) not in sys.path:
        sys.path.insert(0, str(gates))
    import verify_consented_footage  # noqa: E402  (protected tooling, imported by path like its peers)
    return verify_consented_footage


def verified_clip(clip_id: str, parts: list[Path], table=None) -> dict:
    """The protected content check (tools/gates/verify_consented_footage.py) over every part BEFORE the clip is read;
    then each part is read once more as one stream whose length and sha256 must equal the frozen table's, and the
    header, token and frame count come from those very bytes. ``table`` exists for fixture tests."""
    gate = _gates_module()
    table = gate.load_consent_table() if table is None else table
    result = gate.verify(clip_id, [str(p) for p in parts], table=table)
    refuse(result.ok, "FOOTAGE_NOT_VERIFIED", f"{clip_id} content check {_show(result.status)}")
    header, frames = None, 0
    for index, (part, expected) in enumerate(zip(parts, table["clips"][clip_id])):
        length, sha, prefix = _hash_with_prefix(part)
        refuse(length == expected[0] and sha == str(expected[1]).lower(), "FOOTAGE_NOT_VERIFIED",
               f"{clip_id} part {index} changed after its content check")
        if index == 0:
            header = parse_clip_header(prefix)
        part_frames = _mlvi(prefix)[1]
        refuse(part_frames > 0, "BAD_CLIP", f"{clip_id} part {index} declares no frames")
        frames += part_frames
    header["frames"] = frames
    return header


# --------------------------------------------------------------------------------------------- consent

def _git_env() -> dict:
    """The caller's environment minus every git selector or side channel (the DualVenueRunner git wrapper's rule)."""
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")}
    env.update(GIT_TERMINAL_PROMPT="0", GIT_NO_LAZY_FETCH="1", GIT_TRACE="0", GIT_TRACE2="0", GIT_TRACE2_EVENT="0",
               GIT_TRACE2_PERF="0", GIT_CONFIG_NOSYSTEM="1")
    return env


def committed_consent(repo: Path = REPO) -> dict:
    """The consent registry exactly as committed at HEAD of the producer's own checkout (the dual-venue runner's rule):
    never the working copy and never a caller-chosen repository."""
    raw = subprocess.check_output(["git", "--no-replace-objects", "-C", str(repo), "show", "HEAD:" + CONSENT_PATH],
                                  timeout=30, env=_git_env(), stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    work = (repo / CONSENT_PATH).read_bytes()
    refuse(raw.replace(b"\r\n", b"\n") == work.replace(b"\r\n", b"\n"), "CONSENT_NOT_COMMITTED",
           "working copy of the consent registry differs from HEAD")
    data = _loads(raw.decode("utf-8"))
    refuse(isinstance(data, dict) and data.get("schema") == CONSENT_SCHEMA and isinstance(data.get("records"), list),
           "CONSENT_NOT_COMMITTED", "the consent registry is not the dual-venue consent schema")
    return data


def _timestamp(value) -> bool:
    if not isinstance(value, str):
        return False
    try:
        datetime.datetime.fromisoformat(value.replace("Z", "+00:00"))
    except ValueError:
        return False
    return True


def require_consent(registry: dict, host: str, clip_id: str) -> None:
    """A per-clip owner record whose ownerLine is exactly 'CLIP <venue>: <clip>' (venue as named or with its hyphens
    removed) for THIS venue and clip, hashing to its ownerLineSha256, with a timestamp -- DualVenueRunner's rule."""
    refuse(clip_id in CONSENTED_CLIPS, "CLIP_NOT_APPROVED", f"{_show(clip_id)} is not one of {CONSENTED_CLIPS}")
    refuse(registry.get("schema") == CONSENT_SCHEMA, "CLIP_NOT_APPROVED", "the registry is not the consent schema")
    spellings = {f"CLIP {host}: {clip_id}", f"CLIP {host.replace('-', '')}: {clip_id}"}
    for rec in registry.get("records") or []:
        if not isinstance(rec, dict) or set(rec) != CONSENT_RECORD_KEYS:
            continue
        if rec["venue"] == host and rec["clipId"] == clip_id and rec["recordedBy"] == "owner" \
                and rec["ownerLine"] in spellings and _timestamp(rec["recordedUtc"]) \
                and hashlib.sha256(rec["ownerLine"].encode("utf-8")).hexdigest() == rec["ownerLineSha256"]:
            return
    raise Refusal("CLIP_NOT_APPROVED", f"no committed per-clip owner record for {host}/{clip_id}")


# --------------------------------------------------------------------------------------------- evidence parsing

def claims_from_raw(raw: bytes | None) -> frozenset:
    """The cells a session file claims, read leniently and before any validation, so an invalid or truncated copy still
    makes its cells duplicates. A file whose scale cannot be read claims every cell."""
    if raw is None:
        return ALL_CELLS
    records = []
    for line in raw.split(b"\n"):
        try:
            rec = _loads(line.decode("utf-8"))
        except (ValueError, UnicodeDecodeError):
            continue
        if isinstance(rec, dict):
            records.append(rec)
    head = next((r for r in records if r.get("kind") == "session"), None)
    scale = head.get("requested_scale") if head else None
    if type(scale) is not int or scale not in SCALES:
        return ALL_CELLS
    phases = [r.get("phase") for r in records if r.get("kind") == "phase"]
    if any(p not in MODES for p in phases):
        return ALL_CELLS
    # a phase named twice in one file is claimed twice: return a multiset as (cell, ordinal) pairs folded below
    return frozenset(((scale, p), i) for i, p in enumerate(phases))


def parse_session(name: str, raw: bytes) -> dict:
    """Parse one session from the exact bytes that are hashed. LF-separated, one JSON object per line, no blank line,
    a trailing LF, the session record first and the end record last and only there, ending with its stream digest."""
    refuse(SESSION_NAME.fullmatch(name) is not None, "BAD_EVIDENCE", "session file name is not <name>.jsonl")
    refuse(raw.endswith(b"\n"), "BAD_EVIDENCE", f"{name} does not end with LF (truncated session)")
    lines = raw[:-1].split(b"\n")
    records = []
    for n, line in enumerate(lines):
        refuse(line.strip() != b"", "BAD_EVIDENCE", f"{name}:{n + 1} blank line")
        try:
            rec = _loads(line.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError):
            raise Refusal("BAD_EVIDENCE", f"{name}:{n + 1} is not one JSON object") from None
        refuse(isinstance(rec, dict), "BAD_EVIDENCE", f"{name}:{n + 1} is not an object")
        records.append(rec)
    head = records[0]
    refuse(set(head) == HEAD_KEYS and head["schema"] == SCHEMA and head["kind"] == "session", "BAD_EVIDENCE",
           f"{name} does not start with an exact {SCHEMA} session record")
    refuse(len(records) >= 2 and records[-1].get("kind") == "end", "BAD_EVIDENCE", f"{name} has no end record")
    refuse(all(r.get("kind") != "end" for r in records[1:-1]), "BAD_EVIDENCE", f"{name} has an end before its last line")
    refuse(all(r.get("kind") != "session" for r in records[1:]), "BAD_EVIDENCE", f"{name} has a second session record")
    m = END_LINE.fullmatch(lines[-1])
    refuse(m is not None, "BAD_EVIDENCE", f'{name} end record must close with ,"stream_sha256":"<64 hex>"}}')
    covered = raw[:len(raw) - len(lines[-1]) - 1] + m.group(1)   # every byte but the digest value and its closing
    return {"name": name, "sha256": hashlib.sha256(raw).hexdigest(), "head": head, "events": records[1:],
            "covered": covered, "stream_sha256": m.group(2).decode("ascii"), "claims": claims_from_raw(raw)}


def load_session(path: Path) -> dict:
    """One read: the parse and the hash see the same bytes."""
    return parse_session(path.name, path.read_bytes())


def check_session_identity(session: dict, binding: dict, host: str, clips: dict, nonces: dict) -> None:
    head, name = session["head"], session["name"]
    refuse(isinstance(head["source"], str) and SHA40.fullmatch(head["source"]) is not None
           and head["source"] == binding["source"], "UNBOUND_BINARY", f"{name} source is not the bound request source")
    refuse(all(isinstance(head[k], str) and HEX64.fullmatch(head[k]) is not None for k in ("exe_sha256", "dll_sha256"))
           and head["exe_sha256"] == binding["exe"] and head["dll_sha256"] == binding["dll"], "UNBOUND_BINARY",
           f"{name} binaries are not the independently bound exe/dll")
    refuse(head["host"] == host, "WRONG_HOST", f"{name} host {_show(head['host'])} is not {host}")
    refuse(head["loop"] is False, "LOOPING", f"{name} did not declare loop=false")
    refuse(type(head["requested_scale"]) is int and head["requested_scale"] in SCALES, "BAD_SCALE",
           f"{name} requested_scale {_show(head['requested_scale'])}")
    _uint(head["pid"], "BAD_EVIDENCE", f"{name} pid", lo=1)
    expected_clips = {slot: c["token"] for slot, c in clips.items()}
    refuse(head["clips"] == expected_clips, "CROSS_CLIP", f"{name} clip slots are not the CLI's consented A and B")
    nonce = nonces.get(name)
    refuse(nonce is not None, "UNCHALLENGED", f"{name} was never issued a challenge for this request and binding")
    refuse(head["nonce"] == nonce, "STALE_EVIDENCE", f"{name} does not carry its issued nonce")
    stream = hashlib.sha256(STREAM_DOMAIN + nonce.encode("ascii") + b"\0" + session["covered"]).hexdigest()
    refuse(session["stream_sha256"] == stream, "STALE_EVIDENCE", f"{name} stream digest does not verify")


def _check_present(p: dict, mode: str, scale: int, clips_by_token: dict, loaded: str | None) -> None:
    """Every presentation in a phase, whether or not it lands in the row."""
    serial = _uint(p.get("serial"), "BAD_EVIDENCE", "serial", lo=1, hi=2 ** 63 - 1)
    refuse(p.get("painted_serial") == serial and type(p.get("painted_serial")) is int, "MISSED_PRESENT",
           f"serial {serial} painted as {_show(p.get('painted_serial'))}")
    refuse(p.get("clip") == loaded and loaded in clips_by_token, "CROSS_CLIP",
           f"serial {serial} shows clip {_show(p.get('clip'))} while {_show(loaded)} is loaded")
    clip = clips_by_token[loaded]
    _uint(p.get("frame"), "BAD_EVIDENCE", f"serial {serial} frame", hi=clip["frames"] - 1)
    refuse(type(p.get("requested_scale")) is int and p["requested_scale"] == scale, "BAD_SCALE",
           f"serial {serial} requested {_show(p.get('requested_scale'))} in an s{scale} session")
    actual = p.get("actual_scale")
    refuse(type(actual) is int and actual in SCALES, "BAD_SCALE", f"serial {serial} actual {_show(actual)}")
    backend, route = p.get("backend"), p.get("route")
    refuse(backend in BACKENDS, "SILENT_FALLBACK", f"serial {serial} backend {_show(backend)}")
    refuse(route in ROUTES[backend], "SILENT_FALLBACK", f"serial {serial} {backend} on route {_show(route)}")
    refuse("reason" in p and isinstance(p["reason"], str), "BAD_REASON", f"serial {serial} has no reason string")
    reason = p["reason"]
    if backend == "cuda":
        refuse(reason in ("", DECLARED_CLAMP), "BAD_REASON", f"serial {serial} CUDA reason {_show(reason)}")
    else:
        refuse(REASON.fullmatch(reason) is not None and reason != DECLARED_CLAMP, "SILENT_FALLBACK",
               f"serial {serial} cpu-fallback without a reason code")
    clamp_mode = scale == 8 or mode in ("seek", "pause")
    if actual != scale:
        refuse(backend == "cuda" and actual == 1 and clamp_mode and reason == DECLARED_CLAMP, "BAD_SCALE",
               f"serial {serial} s{scale} {mode} presented at {actual} without the declared CUDA clamp")
    else:
        refuse(reason != DECLARED_CLAMP, "BAD_REASON", f"serial {serial} declares a clamp it did not apply")
    if route == NO_READBACK_ROUTE and clamp_mode and scale != 1:
        # MainWindowGpuPreviewPolicy: the texture route honours 2x/4x only in active playback; 8x, paused and scrubbed
        # texture frames present at full resolution.
        refuse(actual == 1, "BAD_SCALE", f"serial {serial} texture route claims {actual}x in s{scale} {mode}")
    d = p.get("digest")
    refuse(isinstance(d, dict), "BAD_DIGEST", f"serial {serial} has no digest object")
    refuse(d.get("basis") in ALLOWED_BASES, "SUBSTITUTE_IMAGE", f"serial {serial} digest basis {_show(d.get('basis'))}")
    if mode == "no-readback":
        refuse(backend == "cuda", "SILENT_FALLBACK", f"no-readback serial {serial} fell back to {backend}")
        refuse(route == NO_READBACK_ROUTE and d["basis"] == NO_READBACK_BASIS, "READBACK",
               f"no-readback serial {serial} left the texture route or was digested on the host")
    refuse(d["basis"] == BASIS_FOR_ROUTE[route], "SUBSTITUTE_IMAGE",
           f"serial {serial} digest basis {d['basis']} does not describe the {route} route")
    sha = d.get("sha256")
    refuse(isinstance(sha, str) and HEX64.fullmatch(sha) is not None and sha != "0" * 64, "BAD_DIGEST",
           f"serial {serial} digest is not 64 lowercase hex")
    refuse(type(d.get("width")) is int and type(d.get("height")) is int and d["width"] == clip["display_width"]
           and d["height"] == clip["display_height"], "BAD_ASPECT",
           f"serial {serial} digest is {_show(d.get('width'))}x{_show(d.get('height'))}, the aspect rule gives "
           f"{clip['display_width']}x{clip['display_height']}")


def _phases(session: dict, clips: dict) -> list[dict]:
    """Split a session into its phases; validate ordering, every presentation, and the cumulative counters."""
    clips_by_token = {c["token"]: c for c in clips.values()}
    scale = session["head"]["requested_scale"]
    phases: list[dict] = []
    last_seq, last_serial = 0, 0
    counters = (0, 0)
    current = None
    loaded: str | None = None
    for ev in session["events"]:
        kind = ev.get("kind")
        refuse(kind in EVENT_KINDS, "BAD_EVIDENCE", f"{session['name']} unknown record kind {_show(kind)}")
        seq = _uint(ev.get("seq"), "BAD_EVIDENCE", f"{session['name']} seq", lo=1, hi=2 ** 63 - 1)
        refuse(seq > last_seq, "BAD_EVIDENCE", f"{session['name']} seq {seq} not increasing")
        last_seq = seq
        if kind == "loop":
            raise Refusal("LOOPING", f"{session['name']} looped at seq {seq}")
        if kind in ("phase", "end"):
            now = (_uint(ev.get("processing_readbacks"), "BAD_EVIDENCE", "processing_readbacks", hi=2 ** 63 - 1),
                   _uint(ev.get("capture_readbacks"), "BAD_EVIDENCE", "capture_readbacks", hi=2 ** 63 - 1))
            refuse(now[0] >= counters[0] and now[1] >= counters[1], "BAD_EVIDENCE",
                   f"{session['name']} readback counters went backwards at seq {seq}")
            counters = now
            if current is not None:
                current["end"] = ev
            if kind == "end":
                current = None
                continue
            refuse(ev.get("phase") in MODES, "BAD_EVIDENCE", f"unknown phase {_show(ev.get('phase'))}")
            refuse(loaded is not None, "BAD_EVIDENCE", f"{session['name']} starts a phase before opening clip A")
            current = {"mode": ev["phase"], "start": ev, "events": [], "end": None, "clip_at_start": loaded,
                       "index": len(phases)}
            phases.append(current)
            continue
        if current is None:
            refuse(kind == "clip_open" and not phases and loaded is None, "BAD_EVIDENCE",
                   f"{session['name']} {kind} at seq {seq} outside any phase")
        else:
            refuse(kind in PHASE_KINDS[current["mode"]], "BAD_EVIDENCE",
                   f"{session['name']} {kind} is not allowed in a {current['mode']} phase")
        if kind == "clip_open":
            token = ev.get("token")
            refuse(token in clips_by_token, "CROSS_CLIP", f"{session['name']} opened undeclared clip {_show(token)}")
            refuse(current is not None or token == clips["A"]["token"], "BAD_EVIDENCE",
                   f"{session['name']} must open clip A first")
            loaded = token
        elif kind == "seek":
            _uint(ev.get("target_frame"), "BAD_EVIDENCE", "seek target_frame", hi=clips_by_token[loaded]["frames"] - 1)
            refuse(type(ev.get("request_serial")) is int and ev["request_serial"] == last_serial, "STALE_PRESENT",
                   f"{session['name']} seek request_serial {_show(ev.get('request_serial'))} is not the last "
                   f"presented serial {last_serial}")
            ev["_clip"] = loaded
        elif kind == "pause":
            _uint(ev.get("frame"), "BAD_EVIDENCE", "pause frame", hi=clips_by_token[loaded]["frames"] - 1)
            ev["_clip"] = loaded
            current["paused"] = True
        elif kind == "present":
            serial = _uint(ev.get("serial"), "BAD_EVIDENCE", "serial", lo=1, hi=2 ** 63 - 1)
            refuse(serial > last_serial, "STALE_PRESENT", f"{session['name']} serial {serial} not after {last_serial}")
            # a pause phase's lead-in is active playback; only what is shown after the pause is a paused frame
            mode = current["mode"]
            if mode == "pause" and not current.get("paused"):
                mode = "pause-lead-in"
            _check_present(ev, mode, scale, clips_by_token, loaded)
            last_serial = serial
        if current is not None:
            current["events"].append(ev)
    for ph in phases:
        refuse(ph["end"] is not None, "BAD_EVIDENCE", f"{session['name']} phase {ph['mode']} never closed")
    return phases


def _presents(phase: dict) -> list[dict]:
    return [e for e in phase["events"] if e.get("kind") == "present"]


def _row_presents(mode: str, phase: dict) -> list[dict]:
    """The presentations a row is made of. A pause row is what was shown while paused; the playing lead-in that
    reaches the pause frame is validated like every presentation but is not part of the paused row."""
    if mode == "pause":
        idx = [i for i, e in enumerate(phase["events"]) if e.get("kind") == "pause"]
        refuse(len(idx) == 1, "BAD_EVIDENCE", "a pause phase needs exactly one pause")
        return [e for e in phase["events"][idx[0]:] if e.get("kind") == "present"]
    return _presents(phase)


def build_row(scale: int, mode: str, phase: dict, clips_by_token: dict) -> dict:
    presents = _row_presents(mode, phase)
    refuse(presents, "MISSED_PRESENT", f"{mode} s{scale} has no presentation")
    backend = {p["backend"] for p in presents}
    refuse(len(backend) == 1, "SILENT_FALLBACK", f"{mode} s{scale} mixes backends")
    backend = backend.pop()
    actual = {p["actual_scale"] for p in presents}
    refuse(len(actual) == 1, "BAD_SCALE", f"{mode} s{scale} mixes actual scales")
    actual = actual.pop()
    reasons = {p["reason"] for p in presents}
    refuse(len(reasons) == 1, "BAD_REASON", f"{mode} s{scale} mixes reasons")
    reason = reasons.pop()
    cuda = backend == "cuda"
    if mode == "no-readback" and scale == 8:
        refuse(actual == 1, "BAD_SCALE", "no-readback s8 must present the declared 8x->1x clamp")
    digests = [p["digest"]["sha256"] for p in presents]
    trace = [f"{p['clip']}:{p['frame']}" for p in presents]
    # Every presentation was checked against its own clip's display size. The row's single size is the size of
    # trace[0]'s clip (clip A for aba), which is what the scanner pins as rawc_width x rawc_height.
    first = clips_by_token[presents[0]["clip"]]
    start, end = phase["start"], phase["end"]
    processing = end["processing_readbacks"] - start["processing_readbacks"]
    capture = end["capture_readbacks"] - start["capture_readbacks"]
    if mode == "no-readback":
        refuse(processing == 0 and capture == 0, "READBACK",
               f"no-readback s{scale} processing={processing} capture={capture}")
    chain = hashlib.sha256(("mlvapp.preview-row.v1\n" + "\n".join(
        f"{t} {d}" for t, d in zip(trace, digests))).encode("ascii")).hexdigest()
    return {"scale": scale, "mode": mode, "actual_scale": actual, "frames": len(presents),
            "cuda_frames": len(presents) if cuda else 0, "trace": trace, "display_hash": chain,
            "display_width": first["display_width"], "display_height": first["display_height"],
            "readbacks": processing, "reason": reason, "backend": backend, "capture_readbacks": capture,
            "serials": [p["serial"] for p in presents], "frame_digests": digests}


def _mode_rules(mode: str, phase: dict, scale: int, clips: dict) -> None:
    events = phase["events"]
    a, b = clips["A"]["token"], clips["B"]["token"]
    if mode == "seek":
        refuse(any(e.get("kind") == "seek" for e in events), "MISSED_PRESENT", f"seek s{scale} has no seek request")
        pending = None
        for e in events:
            if e.get("kind") == "seek":
                refuse(pending is None, "MISSED_PRESENT", f"seek s{scale} target was never presented before the next seek")
                pending = e
            elif e.get("kind") == "present":
                refuse(pending is not None, "STALE_PRESENT", f"seek s{scale} serial {e['serial']} not requested by a seek")
                refuse(e["frame"] == pending["target_frame"] and e["clip"] == pending["_clip"], "STALE_PRESENT",
                       f"seek s{scale} serial {e['serial']} frame {e['frame']} for target {pending['target_frame']}")
                pending = None
        refuse(pending is None, "MISSED_PRESENT", f"seek s{scale} target was never presented")
    elif mode == "pause":
        idx = [i for i, e in enumerate(events) if e.get("kind") == "pause"]
        refuse(len(idx) == 1, "BAD_EVIDENCE", f"pause s{scale} needs exactly one pause")
        pause = events[idx[0]]
        before = [e for e in events[:idx[0]] if e.get("kind") == "present"]
        after = [e for e in events[idx[0]:] if e.get("kind") == "present"]
        refuse(before and after, "MISSED_PRESENT", f"pause s{scale} needs presents while playing and while paused")
        ident = (pause["_clip"], pause["frame"])
        refuse((before[-1]["clip"], before[-1]["frame"]) == ident and
               all((p["clip"], p["frame"]) == ident for p in after), "STALE_PRESENT",
               f"pause s{scale} paused on frame {pause['frame']} but showed another frame or clip")
    elif mode == "aba":
        switches = [e for e in events if e.get("kind") == "clip_open"]
        refuse(len(switches) == 2 and phase["clip_at_start"] == a and switches[0]["token"] == b
               and switches[1]["token"] == a and a != b, "CLIP_REUSE", f"aba s{scale} is not slot A -> B -> A")
        segments, seg = [[]], 0
        for e in events:
            if e.get("kind") == "clip_open":
                seg += 1
                segments.append([])
            elif e.get("kind") == "present":
                segments[seg].append(e)
        refuse([len(s) for s in segments] == [1, 1, 1], "MISSED_PRESENT",
               f"aba s{scale} needs one presentation per clip segment, saw {[len(s) for s in segments]}")
        pa, pb, pc = (s[0] for s in segments)
        refuse(pa["clip"] == pc["clip"] == a and pb["clip"] == b and pa["frame"] == pc["frame"], "CLIP_REUSE",
               "aba did not return to the same frame of clip A")
        refuse(pa["digest"]["sha256"] == pc["digest"]["sha256"], "STALE_PRESENT",
               "aba return to clip A did not re-present clip A's pixels")
    elif mode == "cold":
        refuse(phase["index"] == 0, "NOT_COLD", f"cold s{scale} is not the first phase of a fresh process")


def _unchanged_tail(session: dict) -> None:
    seen: dict[str, str] = {}
    for ev in session["events"]:
        if ev.get("kind") != "present":
            continue
        sha = ev["digest"]["sha256"]
        ident = f"{ev['clip']}:{ev['frame']}"
        other = seen.setdefault(sha, ident)
        refuse(other == ident, "UNCHANGED_IMAGE", f"{session['name']} frames {other} and {ident} share one image")


def _shape(exc: Exception) -> Refusal:
    return exc if isinstance(exc, Refusal) else Refusal("BAD_EVIDENCE", f"malformed evidence ({type(exc).__name__})")


SHAPE_ERRORS = (ValueError, TypeError, AttributeError, KeyError, IndexError)


def assemble(sessions: list[dict], binding: dict, host: str, clips: dict, nonces: dict,
             other_claims: list = ()) -> tuple[list[dict], list[dict]]:
    """Return (rows, refusals). A refusal names the (scale, mode) it costs; rows hold only proven cells.
    ``other_claims`` are the lenient claims of evidence files that could not be read or parsed."""
    clips_by_token = {c["token"]: c for c in clips.values()}
    refusals: list[dict] = []
    counts: dict[tuple, int] = {}
    for claim in [s["claims"] for s in sessions] + list(other_claims):
        for item in claim:
            cell = item[0] if isinstance(item[0], tuple) else item
            counts[cell] = counts.get(cell, 0) + 1
    duplicates = {cell for cell, n in counts.items() if n > 1}
    for scale, mode in sorted(duplicates, key=lambda c: (c[0], MODES.index(c[1]))):
        refusals.append({"scale": scale, "mode": mode, "code": "DUPLICATE",
                         "detail": f"DUPLICATE: {mode} s{scale} is claimed {counts[(scale, mode)]} times"})
    cells: dict[tuple[int, str], tuple[dict, dict]] = {}
    for session in sessions:
        try:
            check_session_identity(session, binding, host, clips, nonces)
            phases = _phases(session, clips)
            _unchanged_tail(session)
        except SHAPE_ERRORS as exc:
            r = _shape(exc)
            refusals.append({"session": _safe_name(session["name"]), "code": r.code, "detail": str(r)})
            continue
        scale = session["head"]["requested_scale"]
        for ph in phases:
            key = (scale, ph["mode"])
            if key not in duplicates:
                cells[key] = (session, ph)
    rows = []
    cold_by_scale: dict[int, tuple[str, dict, dict]] = {}
    for (scale, mode), (session, ph) in sorted(cells.items(), key=lambda kv: (kv[0][0], MODES.index(kv[0][1]))):
        try:
            row = build_row(scale, mode, ph, clips_by_token)
            _mode_rules(mode, ph, scale, clips)
            if mode == "cold":
                cold_by_scale[scale] = (session["name"], ph, row)
            if mode == "warm":
                cold = cold_by_scale.get(scale)
                refuse(cold is not None and cold[0] == session["name"] and ph["index"] > cold[1]["index"], "NOT_WARM",
                       f"warm s{scale} does not follow a proven cold phase in the same process")
                refuse(row["trace"] == cold[2]["trace"] and row["frame_digests"] == cold[2]["frame_digests"],
                       "NOT_WARM", f"warm s{scale} did not re-present cold's frames with cold's pixels")
            row["evidence_sha256"] = session["sha256"]
            row["pid"] = session["head"]["pid"]
            rows.append(row)
        except SHAPE_ERRORS as exc:
            r = _shape(exc)
            refusals.append({"scale": scale, "mode": mode, "code": r.code, "detail": str(r)})
    have = {(r["scale"], r["mode"]) for r in rows}
    for scale in SCALES:
        for mode in MODES:
            if (scale, mode) not in have and not any(f.get("scale") == scale and f.get("mode") == mode
                                                     for f in refusals):
                refusals.append({"scale": scale, "mode": mode, "code": "MISSING",
                                 "detail": f"MISSING: no proven evidence for {mode} s{scale}"})
    return rows, refusals


# --------------------------------------------------------------------------------------------- paths and publishing

def _not_approved(path: Path, what: str) -> None:
    """Neither the given nor the resolved path may sit under an approved directory or be a reference."""
    for p in (path, path.resolve()):
        refuse("approved" not in {part.lower() for part in p.parts}, "SELF_SIGNED",
               f"the producer never touches an approved directory ({what})")
        refuse(p.name.lower() != "preview-reference.json", "SELF_SIGNED", f"the producer never touches a reference ({what})")


def _inside(path: Path, root: Path) -> bool:
    try:
        path.relative_to(root)
    except ValueError:
        return False
    return True


def _check_out(out: Path, inputs: list[Path]) -> Path:
    """The output is a plain file, not under approved, not a reference, and not inside any input directory or equal to
    any input file. Returns its fully resolved spelling, which every later operation uses."""
    _not_approved(out, "output")
    refuse(not out.is_symlink() and not (out.exists() and not out.is_file()), "SELF_SIGNED",
           "the output must be a plain file path")
    real = out.parent.resolve() / out.name
    _not_approved(real, "output")
    for item in inputs:
        root = item.resolve()
        refuse(real != root and not _inside(real, root), "INPUT_OVERWRITE", "the output may not replace or sit in an input")
    return real


def publish(real_out: Path, doc: dict) -> None:
    """Atomic: a fresh, exclusively created staging file in the resolved output directory, then one replace."""
    real_out.parent.mkdir(parents=True, exist_ok=True)
    parent = real_out.parent.resolve()
    _not_approved(parent / real_out.name, "output")
    fd, staging = tempfile.mkstemp(prefix=".preview-matrix-", suffix=".partial", dir=str(parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(json.dumps(doc, indent=2) + "\n")
        os.replace(staging, parent / real_out.name)
    except BaseException:
        try:
            os.unlink(staging)
        except OSError:
            pass
        raise


def _read_json_bytes(path: Path, code: str, what: str) -> tuple[dict, str]:
    """One read: the parsed object and the sha256 of exactly those bytes."""
    try:
        raw = path.read_bytes()
        data = _loads(raw.decode("utf-8"))
    except (OSError, UnicodeDecodeError, ValueError):
        raise Refusal(code, f"{what} is missing or not JSON") from None
    refuse(isinstance(data, dict), code, f"{what} is not an object")
    return data, hashlib.sha256(raw).hexdigest()


def load_binding(request: Path) -> tuple[dict, dict, str, str]:
    plan, plan_sha = _read_json_bytes(request / "request.json", "UNBOUND_BINARY", "request.json")
    binding, binding_sha = _read_json_bytes(request / "binding.json", "UNBOUND_BINARY",
                                            "binding.json (run gpu_evidence.py --bind first)")
    refuse(plan.get("host") in HOSTS and binding.get("host") == plan.get("host"), "WRONG_HOST",
           "binding and request disagree on the host")
    refuse(isinstance(plan.get("source"), str) and SHA40.fullmatch(plan["source"]) is not None
           and binding.get("source") == plan["source"], "UNBOUND_BINARY", "binding and request disagree on the source")
    refuse(all(isinstance(binding.get(k), str) and HEX64.fullmatch(binding[k]) is not None for k in BINDING_HEX),
           "UNBOUND_BINARY", "binding.json lacks a 64-hex exe, dll, archive or manifest digest")
    return plan, binding, plan_sha, binding_sha


def _challenge_path(evidence: Path, session: str) -> Path:
    return evidence / (session + CHALLENGE_SUFFIX)


def load_nonce(evidence: Path, session: str, request_sha: str, binding_sha: str) -> str:
    path = _challenge_path(evidence, session)
    refuse(path.is_file() and not path.is_symlink(), "UNCHALLENGED", f"{session} was never issued a challenge")
    doc, _ = _read_json_bytes(path, "UNCHALLENGED", f"{session} challenge")
    refuse(doc.get("schema") == CHALLENGE_SCHEMA and doc.get("session") == session and isinstance(doc.get("nonce"), str)
           and HEX32.fullmatch(doc["nonce"]) is not None, "UNCHALLENGED", f"{session} challenge is malformed")
    refuse(doc.get("request_sha256") == request_sha and doc.get("binding_sha256") == binding_sha, "STALE_EVIDENCE",
           f"{session} was challenged for another request, attempt or binding")
    return doc["nonce"]


def issue_challenge(request: Path, evidence: Path, session: str) -> str:
    """Create, once and exclusively, the challenge of one session before it is launched. The request and binding are
    read once and the challenge records the sha256 of exactly those bytes. Refuses after a result exists."""
    _not_approved(request, "request")
    _not_approved(evidence, "evidence")
    refuse(SESSION_NAME.fullmatch(session) is not None, "BAD_EVIDENCE", "session file name is not <name>.jsonl")
    _, _, request_sha, binding_sha = load_binding(request)
    refuse(not (request / "result.json").exists(), "LATE_CHALLENGE", "the request already has a result")
    real = evidence.resolve()
    real.mkdir(parents=True, exist_ok=True)
    _not_approved(real, "evidence")
    refuse(not (real / session).exists(), "LATE_CHALLENGE", f"{session} already has evidence")
    nonce = secrets.token_hex(16)
    doc = {"schema": CHALLENGE_SCHEMA, "session": session, "nonce": nonce, "request_sha256": request_sha,
           "binding_sha256": binding_sha}
    path = _challenge_path(real, session)
    try:
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_BINARY", 0), 0o644)
    except FileExistsError:
        raise Refusal("BAD_EVIDENCE", f"{session} was already issued a challenge") from None
    with os.fdopen(fd, "wb") as fh:
        fh.write((json.dumps(doc) + "\n").encode("utf-8"))
    if (request / "result.json").exists():
        # a result appeared while issuing: the challenge would postdate the terminal receipt, so withdraw it
        os.unlink(path)
        raise Refusal("LATE_CHALLENGE", "the request gained a result while the challenge was issued")
    return nonce


def _parse_clip(spec: str) -> tuple[str, str, list[Path]]:
    m = re.fullmatch(r"([AB])=([A-Z0-9-]+)=(.+)", spec)
    if not m:
        raise argparse.ArgumentTypeError("--clip takes SLOT=CLIPID=PART[|PART...], e.g. A=M16-1243=<venue parts>")
    return m.group(1), m.group(2), [Path(p) for p in m.group(3).split("|")]


def _read_sessions(evidence: Path) -> tuple[list[dict], list[dict], list]:
    """Every *.jsonl in the evidence directory: parsed sessions, refusals, and the lenient claims of files that could
    not be used. A link, or a file resolving outside the directory or under approved, is never read."""
    sessions, refusals, other_claims = [], [], []
    real = evidence.resolve()
    for path in sorted(real.iterdir()):
        if not path.name.endswith(".jsonl"):
            continue
        name = _safe_name(path.name)
        try:
            refuse(not path.is_symlink() and path.is_file() and path.resolve().parent == real, "SELF_SIGNED",
                   "an evidence file is a link or not a plain file")
            _not_approved(path, "evidence")
            raw = path.read_bytes()
        except Refusal as r:
            refusals.append({"session": name, "code": r.code, "detail": str(r)})
            other_claims.append(ALL_CELLS)
            continue
        except OSError as exc:
            refusals.append({"session": name, "code": "UNREADABLE", "detail": f"UNREADABLE: errno={exc.errno}"})
            other_claims.append(ALL_CELLS)
            continue
        try:
            sessions.append(parse_session(path.name, raw))
        except SHAPE_ERRORS as exc:
            r = _shape(exc)
            refusals.append({"session": name, "code": r.code, "detail": str(r)})
            other_claims.append(claims_from_raw(raw) if SESSION_NAME.fullmatch(path.name) else ALL_CELLS)
    return sessions, refusals, other_claims


def run(args, footage_table=None) -> int:
    parts = [p for _, _, ps in args.clip for p in ps]
    real_out = _check_out(args.out, [args.request, args.evidence] + parts)
    if real_out.exists():
        # remove the earlier result first: whatever happens next, a stale result never survives a rerun
        try:
            os.unlink(real_out)
        except OSError as exc:
            raise Refusal("OUTPUT_LOCKED", f"the earlier output cannot be removed (errno={exc.errno})") from None
    base = {"schema": OUTPUT_SCHEMA, "status": "refused", "running": False, "preview": [], "refusals": []}
    try:
        _not_approved(args.evidence, "evidence")
        _not_approved(args.request, "request")
        plan, binding, request_sha, binding_sha = load_binding(args.request)
        host = plan["host"]
        base.update(source=plan["source"], host=host, exe=binding["exe"], dll=binding["dll"])
        registry = committed_consent()
        clips = {}
        for slot, clip_id, clip_parts in args.clip:
            refuse(slot not in clips, "BAD_EVIDENCE", f"slot {slot} given twice")
            require_consent(registry, host, clip_id)
            clips[slot] = dict(verified_clip(clip_id, clip_parts, footage_table), clip_id=clip_id, slot=slot)
        refuse(set(clips) == set(SLOTS) and clips["A"]["clip_id"] != clips["B"]["clip_id"]
               and clips["A"]["token"] != clips["B"]["token"], "CLIP_REUSE",
               "the matrix needs two different consented clips in slots A and B")
        sessions, refusals, other_claims = _read_sessions(args.evidence)
        nonces = {}
        for s in sessions:
            try:
                nonces[s["name"]] = load_nonce(args.evidence.resolve(), s["name"], request_sha, binding_sha)
            except Refusal:
                pass   # assemble refuses the session as UNCHALLENGED or STALE_EVIDENCE through its missing nonce
        rows, more = assemble(sessions, binding, host, clips, nonces, other_claims)
    except (Refusal, OSError, subprocess.SubprocessError, UnicodeDecodeError) + SHAPE_ERRORS as exc:
        if isinstance(exc, Refusal):
            r = exc
        elif isinstance(exc, OSError):
            r = Refusal("UNREADABLE", f"input unreadable (errno={exc.errno})")
        else:
            r = Refusal("BAD_INPUT", f"input refused ({type(exc).__name__})")
        base["refusals"].append({"code": r.code, "detail": str(r)})
        publish(real_out, base)
        print("REFUSED " + str(r), file=sys.stderr)
        return 1
    refusals += more
    complete = not refusals and len(rows) == len(SCALES) * len(MODES)
    doc = dict(base, status="measured" if complete else "partial",
               clips={s: {"clip_id": c["clip_id"], "token": c["token"], "display_width": c["display_width"],
                          "display_height": c["display_height"], "frames": c["frames"]}
                      for s, c in sorted(clips.items())},
               evidence=[{"file": s["name"], "sha256": s["sha256"]} for s in sessions],
               preview=rows, refusals=refusals)
    publish(real_out, doc)
    for r in refusals:
        print("REFUSED " + r["detail"], file=sys.stderr)
    print(f"preview matrix: {len(rows)}/24 rows proven, status={doc['status']}")
    return 0 if complete else 1


def main(argv=None, footage_table=None) -> int:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = p.add_subparsers(dest="command", required=True)
    c = sub.add_parser("challenge", help="issue a fresh nonce for one session before launching it")
    c.add_argument("--request", type=Path, required=True)
    c.add_argument("--evidence", type=Path, required=True)
    c.add_argument("--session", required=True, help="the session's JSONL file name, e.g. main-s2.jsonl")
    a = sub.add_parser("assemble", help="prove the 24 rows from the sessions")
    a.add_argument("--request", type=Path, required=True, help="request directory with request.json and binding.json")
    a.add_argument("--evidence", type=Path, required=True, help="directory of per-session *.jsonl and their challenges")
    a.add_argument("--clip", type=_parse_clip, action="append", required=True,
                   help="SLOT=CLIPID=PART[|PART...] (venue-local parts, in order; content-verified before reading)")
    a.add_argument("--out", type=Path, required=True, help="output preview-matrix.json (never under approved/)")
    args = p.parse_args(argv)
    try:
        if args.command == "challenge":
            print(issue_challenge(args.request, args.evidence, args.session))
            return 0
        return run(args, footage_table)
    except Refusal as r:
        print("REFUSED " + str(r), file=sys.stderr)
        return 1
    except OSError as exc:
        # never echo the message: it would carry a venue-local footage path
        print(f"REFUSED INPUT: {type(exc).__name__} errno={exc.errno}", file=sys.stderr)
        return 1
    except (subprocess.SubprocessError, UnicodeDecodeError) + SHAPE_ERRORS as exc:
        print(f"REFUSED INPUT: {type(exc).__name__}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
