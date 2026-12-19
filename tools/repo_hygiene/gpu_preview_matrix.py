#!/usr/bin/env python3
"""Assemble the GPU preview matrix (gpu-evidence step 4) from per-presentation evidence -- GPU-PREVIEW-MATRIX-PRODUCER-1.

The pinned scanner's ``check_preview`` (tools/factory/gpu_evidence.py, deployed version a808d558) wants one row per
requested scale 1/2/4/8 and mode cold/warm/seek/pause/aba/no-readback: 24 rows per venue. This module is the producer
side of that contract. It never measures anything itself: it reads the JSONL evidence an opt-in production playback
session writes (schema ``mlvapp.preview-presentation-evidence.v1``, docs/gpu-preview-matrix-producer.md), proves each
row from the presentation records, and writes the rows. Every rule below refuses; nothing is inferred or defaulted.

What a row binds, per presentation: the presented serial (painted on screen, never a superseded or offscreen one), the
original frame number, the pseudonymous clip token (sha256 of the clip's MLVI header block, recomputed here from the
clip on the venue), the actual presented scale, the backend and its fallback/clamp reason, the scoped processing and
capture readback counters, and a digest of the displayed video pixels at the display size that RAWI x getMlvAspectRatio
implies (recomputed here from the clip's own RAWI/RAWC blocks, independently of the app).

Refused on sight: a digest basis other than the displayed video pixels (window/PrintWindow/framebuffer grabs, synthetic
images, raw or recon textures); the same digest on two different frame identities (an unchanged tail image); a stale or
cross-clip presentation after a seek or a clip switch; a presentation not painted under its own serial; display dims that
do not follow the aspect rule; a scale other than the requested one unless it is the declared CUDA clamp; a silent
backend mix; any readback in the no-readback arm; a looping session; evidence whose binaries are not the request's
independently bound ones; a clip that is not one of the two owner-consented ids. It never writes a reference, never
writes under an ``approved`` directory, and never reads one: a measurement cannot sign its own golden.

Exit codes: 0 all 24 rows proven; 1 refused or partial (the output still lists every refusal); 2 usage error.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

SCHEMA = "mlvapp.preview-presentation-evidence.v1"
OUTPUT_SCHEMA = "mlvapp.preview-matrix.v1"
SCALES = (1, 2, 4, 8)
MODES = ("cold", "warm", "seek", "pause", "aba", "no-readback")
HOSTS = ("bachelor", "ultra-magnus")
CONSENTED_CLIPS = ("M16-1243", "M16-1456")
CONSENT_PATH = "tools/profiling/dual-venue/venue-clip-consent.json"
DECLARED_CLAMP = "DECLARED_CLAMP"
# Only the displayed video pixels may be digested. "gpu_presented_digest": the presentation shader's output for the
# presented serial, digested on the GPU at display size; only the 32-byte digest leaves the device.
# "presented_video_pixels": the host buffer the presenter drew for that serial, at display size, with no extra readback.
ALLOWED_BASES = ("gpu_presented_digest", "presented_video_pixels")
NO_READBACK_BASIS = "gpu_presented_digest"
NO_READBACK_ROUTE = "texture_no_readback"
BACKENDS = ("cuda", "cpu-fallback")
# A CUDA presentation came from the recon texture (no readback) or from CUDA recon read back for the host presenter;
# a cpu-fallback presentation came from the CPU pipeline. Any other pairing is a backend claim the route contradicts.
ROUTES = {"cuda": (NO_READBACK_ROUTE, "readback"), "cpu-fallback": ("cpu",)}
EVENT_KINDS = ("clip_open", "phase", "present", "seek", "pause", "end", "loop")
HEX64 = re.compile(r"[0-9a-f]{64}")
TOKEN = re.compile(r"[0-9a-f]{16}")
SHA40 = re.compile(r"[0-9a-f]{40}")
# Every console child of a tool is spawned hidden (tools/repo_hygiene/test_hidden_spawn_flags.py).
_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0) if os.name == "nt" else 0

# platform/qt/StretchFactors.h and src/batch/RawAspectStretchPolicy.h, verbatim values.
_H_RATIO = (1.0, 5.0 / 4.0, 4.0 / 3.0, 3.0 / 2.0, 5.0 / 3.0, 7.0 / 4.0, 9.0 / 5.0, 2.0)
_V_RATIO = (1.0, 5.0 / 3.0, 3.0, 1.0 / 3.0)
_H_FACTOR = (1.0, 1.25, 1.3333, 1.5, 1.6667, 1.75, 1.8, 2.0)
_V_FACTOR = (1.0, 1.6667, 3.0, 0.3333)


class Refusal(ValueError):
    """A typed refusal: ``code`` is stable, the message says what was seen."""

    def __init__(self, code: str, message: str):
        super().__init__(f"{code}: {message}")
        self.code = code


def refuse(ok: bool, code: str, message: str) -> None:
    if not ok:
        raise Refusal(code, message)


# r14 (adversary 57fe0914 A18): a path never reaches the matrix or stderr. Evidence strings are quoted into refusal
# details, so every token that carries a path separator or a drive prefix is redacted where a refusal is recorded.
_PATHLIKE = re.compile(r"\S*[/\\]\S*|\S*(?<![0-9A-Za-z])[A-Za-z]:\S*")


def _scrub(text: str) -> str:
    return _PATHLIKE.sub("<redacted>", text)


def _refusal(r: Refusal, **where) -> dict:
    return dict(where, code=r.code, detail=_scrub(str(r)))


def _no_duplicate_keys(pairs: list) -> dict:
    keys = [k for k, _ in pairs]
    refuse(len(keys) == len(set(keys)), "BAD_EVIDENCE", "a JSON object repeats a key")
    return dict(pairs)


def _no_constant(name: str):
    raise Refusal("BAD_EVIDENCE", f"non-finite JSON number {name}")


def loads_strict(text):
    """json.loads that refuses a repeated key (r14, adversary 57fe0914 A7: json.loads keeps the LAST occurrence, so a
    record could carry a contradicting counter that validation never saw) and NaN/Infinity."""
    return json.loads(text, object_pairs_hook=_no_duplicate_keys, parse_constant=_no_constant)


def _is_int(value) -> bool:
    # r14 (adversary 57fe0914 A6): True == 1 and 21.0 == 21 in Python; the schema's integers are JSON integers only
    return type(value) is int


def _hex64(value) -> bool:
    return isinstance(value, str) and HEX64.fullmatch(value) is not None


def _frame(value, what: str = "frame") -> int:
    # r14 (adversary 57fe0914 A11): an original VIDF frame number is a uint32; -1 is the runtime's unknown-frame sentinel
    refuse(_is_int(value) and 0 <= value <= 0xFFFFFFFF, "BAD_EVIDENCE", f"{what} is not a VIDF frame number: {value!r}")
    return value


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
    """rawAspectStretchSelectionForRatio; no RAWC (0) is an unstretched clip. An unrepresentable ratio refuses."""
    if aspect == 0.0:
        return 1.0, 1.0
    refuse(math.isfinite(aspect) and aspect > 0.0, "BAD_ASPECT", f"aspect {aspect!r}")
    best, pick = math.inf, None
    for h in range(8):
        for v in range(4):
            err = abs(math.log((_V_RATIO[v] / _H_RATIO[h]) / aspect))
            if err < best:
                best, pick = err, (_H_FACTOR[h], _V_FACTOR[v])
    refuse(best <= 0.0002, "BAD_ASPECT", f"aspect {aspect!r} has no stretch selection")
    return pick


def _lround(x: float) -> int:
    return int(math.floor(x + 0.5)) if x >= 0 else -int(math.floor(-x + 0.5))


def display_dims(rawi_width: int, rawi_height: int, aspect: float) -> tuple[int, int]:
    """mainWindowGpuTexturePresentDisplaySize(getMlvWidth, getMlvHeight, stretch from getMlvAspectRatio)."""
    refuse(rawi_width > 1 and rawi_height > 1, "BAD_ASPECT", f"RAWI {rawi_width}x{rawi_height}")
    h, v = stretch_for_aspect(aspect)
    return max(1, _lround(rawi_width * h)), max(1, _lround(rawi_height * v))


# --------------------------------------------------------------------------------------------- clip header (venue)

_HEADER_LIMIT = 1 << 20


def read_clip_header(path: Path, limit: int = _HEADER_LIMIT) -> dict:
    """Read MLVI, RAWI and RAWC from the first blocks of an .MLV. Returns the pseudonymous token and dims, never a path."""
    with open(path, "rb") as fh:
        data = fh.read(limit)
    return parse_clip_header(data)


def read_verified_clip_header(path: Path, expected_length: int, expected_sha256: str) -> dict:
    """r14 (adversary 57fe0914 A13): the header is parsed from the very bytes whose length and sha256 equal the consented
    part, read through ONE handle, so a part replaced after the content check can never supply the clip facts."""
    digest = hashlib.sha256()
    head = bytearray()
    length = 0
    with open(path, "rb") as fh:
        while True:
            chunk = fh.read(1 << 20)
            if not chunk:
                break
            digest.update(chunk)
            length += len(chunk)
            if len(head) < _HEADER_LIMIT:
                head += chunk[:_HEADER_LIMIT - len(head)]
    refuse(length == expected_length and digest.hexdigest() == str(expected_sha256).lower(), "FOOTAGE_NOT_VERIFIED",
           "part 0 changed after its content check")
    return parse_clip_header(bytes(head))


def parse_clip_header(data: bytes) -> dict:
    refuse(len(data) >= 16 and data[:4] == b"MLVI", "BAD_CLIP", "not an MLV file")
    mlvi_size = struct.unpack_from("<I", data, 4)[0]
    refuse(16 <= mlvi_size <= len(data), "BAD_CLIP", "MLVI block size")
    token = hashlib.sha256(b"mlvapp.preview-clip.v1\0" + data[:mlvi_size]).hexdigest()[:16]
    rawi = rawc = None
    off = mlvi_size
    while off + 16 <= len(data) and (rawi is None or rawc is None):
        kind = data[off:off + 4]
        size = struct.unpack_from("<I", data, off + 4)[0]
        refuse(size >= 16, "BAD_CLIP", "block size")
        if kind == b"RAWI" and off + 20 <= len(data):
            w, h = struct.unpack_from("<HH", data, off + 16)
            rawi = {"width": w, "height": h}
        elif kind == b"RAWC" and off + 32 <= len(data):
            bx, sx, by, sy = struct.unpack_from("<BBBB", data, off + 24)
            rawc = {"binning_x": bx, "skipping_x": sx, "binning_y": by, "skipping_y": sy}
        elif kind == b"VIDF":
            break
        off += size
    refuse(rawi is not None, "BAD_CLIP", "no RAWI before the first frame")
    aspect = mlv_aspect_ratio(rawc)
    width, height = display_dims(rawi["width"], rawi["height"], aspect)
    return {"token": token, "rawi_width": rawi["width"], "rawi_height": rawi["height"], "aspect": aspect,
            "display_width": width, "display_height": height}


# --------------------------------------------------------------------------------------------- consent

def committed_consent(repo: Path) -> dict:
    """The consent registry exactly as committed at HEAD (the dual-venue runner's own rule): never the working copy."""
    # r13 pass 1 (adversary 9d02f706 A11): no inherited GIT_* variable reaches git (GIT_TRACE* appends to a file the
    # caller names; GIT_DIR / GIT_INDEX_FILE would answer about another repository), as tools/repo_hygiene/git_env.py
    # clean_git_environment and DualVenueRunner's consent reader do
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")}
    raw = subprocess.check_output(["git", "-C", str(repo), "show", "HEAD:" + CONSENT_PATH], timeout=30,
                                  creationflags=_NO_WINDOW, env=env)
    work = (repo / CONSENT_PATH).read_bytes()
    refuse(raw.replace(b"\r\n", b"\n") == work.replace(b"\r\n", b"\n"), "CONSENT_NOT_COMMITTED",
           "working copy of the consent registry differs from HEAD")
    return loads_strict(raw)


def _gates_on_path() -> None:
    gates = Path(__file__).resolve().parents[1] / "gates"
    if str(gates) not in sys.path:
        sys.path.insert(0, str(gates))


# r15 (fast-suites r14, test_hidden_spawn_flags ToolSpawnSitesTests): the protected gate module is never handed out as a
# value (a returned module is a position whose calls the hidden-spawn scan cannot follow); each use calls it in place.
def _footage_verify(clip_id: str, parts: list[str], table):
    _gates_on_path()
    import verify_consented_footage  # noqa: E402  (protected tooling, imported by path like its peers)
    return verify_consented_footage.verify(clip_id, parts, table=table)


def _footage_table() -> dict:
    _gates_on_path()
    import verify_consented_footage  # noqa: E402  (protected tooling, imported by path like its peers)
    return verify_consented_footage.load_consent_table()


def verify_footage(clip_id: str, parts: list[Path], table=None) -> None:
    """The protected content check (tools/gates/verify_consented_footage.py) BEFORE the clip is opened: every part's
    length and sha256 against the hook's frozen OWNER_CONSENTED_FOOTAGE table. ``table`` exists for fixture tests."""
    result = _footage_verify(clip_id, [str(p) for p in parts], table)
    refuse(result.ok, "FOOTAGE_NOT_VERIFIED", f"{clip_id} content check {result.status}")


def consented_part0(clip_id: str, table=None) -> tuple[int, str]:
    """(length, sha256) of the clip's first part in the same frozen table the content check uses."""
    table = _footage_table() if table is None else table
    parts = table["clips"].get(clip_id)
    refuse(bool(parts), "FOOTAGE_NOT_VERIFIED", f"{clip_id} has no consented parts")
    return int(parts[0][0]), str(parts[0][1])


def require_consent(registry: dict, host: str, clip_id: str) -> None:
    refuse(clip_id in CONSENTED_CLIPS, "CLIP_NOT_APPROVED", f"{clip_id} is not one of {CONSENTED_CLIPS}")
    # r14 (adversary 57fe0914 A14): the owner line is exactly 'CLIP <venue>: <clip id>' for the record's own venue
    # (or that venue with its hyphens removed, the one other spelling DualVenueRunner.psm1's consent reader admits),
    # never a substring match, which let another venue's line or a longer clip id qualify
    spellings = {f"CLIP {v}: {clip_id}" for v in (host, host.replace("-", ""))}
    records = registry.get("records", []) if isinstance(registry, dict) else []
    for rec in records if isinstance(records, list) else []:
        if not isinstance(rec, dict):
            continue
        if rec.get("venue") == host and rec.get("clipId") == clip_id and rec.get("recordedBy") == "owner":
            line = rec.get("ownerLine", "")
            if (isinstance(line, str) and line in spellings
                    and hashlib.sha256(line.encode("utf-8")).hexdigest() == rec.get("ownerLineSha256")):
                return
    raise Refusal("CLIP_NOT_APPROVED", f"no committed per-clip owner record for {host}/{clip_id}")


# --------------------------------------------------------------------------------------------- evidence parsing

def load_session(path: Path) -> dict:
    # r13 pass 1 (adversary 9d02f706 A4): ONE read; the events parsed and the sha256 recorded are of the same bytes
    data = path.read_bytes()
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        raise Refusal("BAD_EVIDENCE", f"{path.name} is not UTF-8") from None
    lines = [ln for ln in text.splitlines() if ln.strip()]
    refuse(lines, "BAD_EVIDENCE", f"{path.name} is empty")
    events = []
    for n, ln in enumerate(lines):
        try:
            events.append(loads_strict(ln))
        except json.JSONDecodeError as exc:
            raise Refusal("BAD_EVIDENCE", f"{path.name}:{n + 1} {exc.msg}") from None
        except Refusal as r:
            raise Refusal(r.code, f"{path.name}:{n + 1} {r}") from None
        # r13 pass 1 (adversary 9d02f706 A7): every record is an object
        refuse(isinstance(events[-1], dict), "BAD_EVIDENCE", f"{path.name}:{n + 1} is not a JSON object")
    head = events[0]
    refuse(head.get("schema") == SCHEMA and head.get("kind") == "session", "BAD_EVIDENCE",
           f"{path.name} does not start with a {SCHEMA} session record")
    refuse(events[-1].get("kind") == "end", "BAD_EVIDENCE", f"{path.name} has no end record (truncated session)")
    # r13 pass 1 (adversary 9d02f706 A3): the end record is the one terminal record; a second one (whose counters would
    # be skipped) is refused
    ends = sum(1 for ev in events if ev.get("kind") == "end")
    refuse(ends == 1, "BAD_EVIDENCE", f"{path.name} has {ends} end records")
    return {"name": path.name, "sha256": hashlib.sha256(data).hexdigest(), "head": head,
            "events": events[1:]}


def _int(value, code: str, what: str) -> int:
    refuse(isinstance(value, int) and not isinstance(value, bool), code, f"{what} is not an integer: {value!r}")
    return value


def check_binding(binding) -> None:
    # r14 (adversary 57fe0914 A8): a bound binary is a sha256; two blanks (an unresolved DLL on both sides) are unbound
    refuse(isinstance(binding, dict) and _hex64(binding.get("exe")) and _hex64(binding.get("dll"))
           and isinstance(binding.get("source"), str) and SHA40.fullmatch(binding["source"]) is not None,
           "UNBOUND_BINARY", "binding exe/dll are not sha256 values or its source is not a commit")


def check_session_identity(session: dict, binding: dict, host: str, clips: dict) -> None:
    head = session["head"]
    name = session["name"]
    refuse(isinstance(head, dict), "BAD_EVIDENCE", f"{name} session record is not a JSON object")
    check_binding(binding)
    refuse(head.get("source") == binding["source"], "UNBOUND_BINARY",
           f"{name} source {head.get('source')!r} is not the bound request source")
    refuse(head.get("exe_sha256") == binding["exe"] and head.get("dll_sha256") == binding["dll"], "UNBOUND_BINARY",
           f"{name} binaries are not the independently bound exe/dll")
    refuse(head.get("host") == host, "WRONG_HOST", f"{name} host {head.get('host')!r} != {host}")
    refuse(head.get("loop") is False, "LOOPING", f"{name} did not declare loop=false")
    refuse(_int(head.get("requested_scale"), "BAD_EVIDENCE", "requested_scale") in SCALES, "BAD_SCALE",
           f"{name} requested_scale {head.get('requested_scale')!r}")
    _int(head.get("pid"), "BAD_EVIDENCE", "pid")
    refuse(isinstance(head.get("clips"), dict) and head["clips"], "BAD_EVIDENCE", f"{name} declares no clips")
    tokens = {c["token"] for c in clips.values()}
    for slot, token in head["clips"].items():
        refuse(token in tokens, "CROSS_CLIP", f"{name} clip slot {slot} token {token!r} is not a consented clip")
        # r15 (adversary 3f4185a1 A8): a declared slot is the request's own slot, so A and B cannot trade places
        refuse(slot in clips and clips[slot]["token"] == token, "CROSS_CLIP",
               f"{name} clip slot {slot!r} does not declare the request's clip for that slot")


def _phases(session: dict) -> list[dict]:
    """Split a session into its phases; validate ordering, serials and paint per presentation."""
    phases: list[dict] = []
    last_seq, last_serial = -1, 0
    current = None
    loaded: str | None = None
    ended = False
    for ev in session["events"]:
        refuse(isinstance(ev, dict), "BAD_EVIDENCE", f"{session['name']} has a record that is not a JSON object")
        # r13 pass 1 (adversary 9d02f706 A3): nothing follows the end record (no second end, no fresh phase)
        refuse(not ended, "BAD_EVIDENCE", f"{session['name']} has a record after its end record")
        kind = ev.get("kind")
        refuse(kind in EVENT_KINDS, "BAD_EVIDENCE", f"{session['name']} unknown record kind {kind!r}")
        seq = _int(ev.get("seq"), "BAD_EVIDENCE", f"{session['name']} seq")
        refuse(seq > last_seq, "BAD_EVIDENCE", f"{session['name']} seq {seq} not increasing")
        last_seq = seq
        if kind == "loop":
            raise Refusal("LOOPING", f"{session['name']} looped at seq {seq}")
        if kind == "phase":
            refuse(ev.get("phase") in MODES, "BAD_EVIDENCE", f"unknown phase {ev.get('phase')!r}")
            if current is not None:
                current["end"] = ev
            current = {"mode": ev["phase"], "start": ev, "events": [], "end": None, "clip_at_start": loaded}
            phases.append(current)
            continue
        # r15 (adversary 3f4185a1 A7, A13): each control record belongs to its own phase. A clip switch happens before
        # the first phase or inside aba, a seek inside seek, a pause inside pause; anywhere else it would put a frame
        # of another clip or another position into a row whose own rules never look for it
        mode_now = current["mode"] if current is not None else None
        if kind == "clip_open":
            refuse(mode_now in (None, "aba"), "CROSS_CLIP",
                   f"{session['name']} switched clips inside the {mode_now} phase at seq {seq}")
        if kind == "seek":
            refuse(mode_now == "seek", "STALE_PRESENT", f"{session['name']} seek inside the {mode_now} phase at seq {seq}")
        if kind == "pause":
            refuse(mode_now == "pause", "STALE_PRESENT",
                   f"{session['name']} pause inside the {mode_now} phase at seq {seq}")
        if kind == "clip_open":
            loaded = ev.get("token")
            refuse(loaded in session["head"]["clips"].values(), "CROSS_CLIP",
                   f"{session['name']} opened undeclared clip {loaded!r} at seq {seq}")
        if kind == "end":
            if current is not None:
                current["end"] = ev
            current = None
            ended = True
            continue
        if kind == "present":
            serial = _int(ev.get("serial"), "BAD_EVIDENCE", "serial")
            refuse(serial > last_serial, "STALE_PRESENT", f"{session['name']} serial {serial} not after {last_serial}")
            refuse(_is_int(ev.get("painted_serial")) and ev["painted_serial"] == serial, "MISSED_PRESENT",
                   f"{session['name']} serial {serial} painted as {ev.get('painted_serial')!r}")
            refuse(isinstance(ev.get("clip"), str) and ev.get("clip") == loaded, "CROSS_CLIP",
                   f"{session['name']} serial {serial} shows clip {ev.get('clip')!r} while {loaded!r} is loaded")
            # r14 (adversary 57fe0914 A11, A17): the record's shape is checked here, before any rule reads it
            _frame(ev.get("frame"))
            refuse(isinstance(ev.get("digest"), dict), "BAD_EVIDENCE", f"{session['name']} serial {serial} digest "
                   "is not a JSON object")
            last_serial = serial
        if kind == "seek":
            # r14 (adversary 57fe0914 A10): a seek records the last presentation serial before its request
            refuse(_is_int(ev.get("request_serial")), "BAD_EVIDENCE", f"{session['name']} seek request_serial")
            _frame(ev.get("target_frame"), "target_frame")
            if current is not None:
                current.setdefault("prior_serial", {})[seq] = last_serial
        if kind == "pause":
            _frame(ev.get("frame"), "pause frame")
        refuse(current is not None or kind in ("clip_open",), "BAD_EVIDENCE",
               f"{session['name']} {kind} at seq {seq} outside any phase")
        if current is not None:
            current["events"].append(ev)
    # r14 (adversary 57fe0914 A17): assemble's own contract, not only the loader's, refuses a session with no end record
    refuse(ended, "BAD_EVIDENCE", f"{session['name']} has no end record (truncated session)")
    # r18 pass 1 (adversary bbb82791 A7): a session that measured nothing is malformed, never silently empty
    refuse(phases, "BAD_EVIDENCE", f"{session['name']} has no phase")
    for ph in phases:
        refuse(ph["end"] is not None, "BAD_EVIDENCE", f"{session['name']} phase {ph['mode']} never closed")
    # r15 (adversary 3f4185a1 A8): the session plays the request's clip A; clip B only ever appears inside aba
    refuse(not phases or phases[0]["clip_at_start"] == session["head"]["clips"].get("A"), "CROSS_CLIP",
           f"{session['name']} does not start on its declared clip A")
    return phases


def _counter(ev: dict, key: str) -> int:
    value = _int(ev.get(key), "BAD_EVIDENCE", key)
    refuse(value >= 0, "BAD_EVIDENCE", f"{key} negative")
    return value


def _presents(phase: dict) -> list[dict]:
    return [e for e in phase["events"] if e.get("kind") == "present"]


def _identity(p: dict) -> str:
    return f"{p['clip']}:{_frame(p.get('frame'))}"


def _check_digest(p: dict, clip: dict) -> dict:
    d = p.get("digest")
    refuse(isinstance(d, dict), "BAD_EVIDENCE", f"serial {p['serial']} digest is not a JSON object")
    basis = d.get("basis")
    refuse(isinstance(basis, str) and basis in ALLOWED_BASES, "SUBSTITUTE_IMAGE",
           f"serial {p['serial']} digest basis {basis!r}")
    sha = d.get("sha256", "")
    refuse(_hex64(sha) and sha != "0" * 64, "BAD_DIGEST", f"serial {p['serial']} digest {sha!r}")
    refuse(_is_int(d.get("width")) and _is_int(d.get("height")) and d["width"] == clip["display_width"]
           and d["height"] == clip["display_height"], "BAD_ASPECT",
           f"serial {p['serial']} digest is {d.get('width')!r}x{d.get('height')!r}, the aspect rule gives "
           f"{clip['display_width']}x{clip['display_height']}")
    return d


# Fallback reasons are the runtime's own words (Debayered16ReconReusePolicy.h, pipeline status tokens): letters, digits,
# spaces and light punctuation. r14 (adversary 57fe0914 A18): never a path separator or a drive colon, so a reason
# copied into preview[].reason can never carry a path.
_REASON = re.compile(r"[A-Za-z0-9 _.,;'()+-]{0,200}")


def _check_presentation(p: dict, scale: int, mode: str, clips_by_token: dict) -> dict:
    """The per-presentation contract every presentation used by a row obeys (r14, adversary 57fe0914 A6, A9)."""
    backend, route = p.get("backend"), p.get("route")
    refuse(isinstance(backend, str) and backend in BACKENDS, "SILENT_FALLBACK",
           f"{mode} s{scale} serial {p.get('serial')} backend {backend!r}")
    refuse(isinstance(route, str) and route in ROUTES[backend], "SILENT_FALLBACK",
           f"{mode} s{scale} {backend} serial {p.get('serial')} on route {route!r}")
    refuse(_is_int(p.get("requested_scale")) and p["requested_scale"] == scale, "BAD_SCALE",
           f"{mode} s{scale} serial {p.get('serial')} requested {p.get('requested_scale')!r}")
    refuse(_is_int(p.get("actual_scale")) and p["actual_scale"] in SCALES, "BAD_SCALE",
           f"{mode} s{scale} serial {p.get('serial')} actual {p.get('actual_scale')!r}")
    # r15 pass 2 (adversary 3f565770 A5): the reason field is required; a missing one is never read as ""
    refuse("reason" in p, "BAD_REASON", f"{mode} s{scale} serial {p.get('serial')} has no reason field")
    reason = p["reason"]
    refuse(isinstance(reason, str) and _REASON.fullmatch(reason) is not None, "BAD_REASON",
           f"{mode} s{scale} serial {p.get('serial')} reason is not a reason code")
    # r15 (adversary 3f4185a1 A6, A10): the scale and reason rules hold per presentation, so a presentation a row is
    # not made of (the pause lead-in) cannot carry an undeclared scale, and a fallback reason is never blank space
    cuda, actual = backend == "cuda", p["actual_scale"]
    if actual != scale:
        # r15 pass 2 (adversary 3f565770 A2): the clamp is declared only on the texture route; the emitter writes
        # undeclared_scale_change for a scale change on the readback route (PreviewPresentationEvidence.cpp:416)
        refuse(cuda and actual == 1 and (scale == 8 or mode in ("seek", "pause")) and reason == DECLARED_CLAMP
               and route == NO_READBACK_ROUTE,
               "BAD_SCALE", f"{mode} s{scale} serial {p.get('serial')} presented at {actual} without the declared "
               "CUDA clamp")
    elif cuda:
        refuse(reason == "", "BAD_REASON", f"{mode} s{scale} serial {p.get('serial')} CUDA presentation carries a reason")
    if not cuda:
        refuse(reason.strip() == reason and reason not in ("", DECLARED_CLAMP), "SILENT_FALLBACK",
               f"{mode} s{scale} serial {p.get('serial')} cpu-fallback without its own reason")
    clip = clips_by_token.get(p.get("clip"))
    refuse(clip is not None, "CROSS_CLIP", f"serial {p.get('serial')} clip {p.get('clip')!r} is not consented")
    _check_digest(p, clip)
    return clip


def _row_presents(mode: str, phase: dict) -> list[dict]:
    """The presentations a row is made of. A pause row is what was shown while paused; the playing lead-in that
    reaches the pause frame is checked by the pause rule but is not part of the paused row."""
    if mode == "pause":
        idx = [i for i, e in enumerate(phase["events"]) if e.get("kind") == "pause"]
        refuse(len(idx) == 1, "BAD_EVIDENCE", "a pause phase needs exactly one pause")
        return [e for e in phase["events"][idx[0]:] if e.get("kind") == "present"]
    return _presents(phase)


def build_row(scale: int, mode: str, phase: dict, clips_by_token: dict) -> dict:
    presents = _row_presents(mode, phase)
    refuse(presents, "MISSED_PRESENT", f"{mode} s{scale} has no presentation")
    # r14 (adversary 57fe0914 A9): every presentation of the phase obeys the per-presentation contract, the pause
    # row's playing lead-in included: the pause rule proves the boundary from that lead-in's frame claim
    for p in _presents(phase):
        _check_presentation(p, scale, mode, clips_by_token)
    backend = {p.get("backend") for p in presents}
    refuse(len(backend) == 1 and backend <= set(BACKENDS), "SILENT_FALLBACK",
           f"{mode} s{scale} backends {sorted(map(str, backend))}")
    backend = backend.pop()
    routes = {p.get("route") for p in presents}
    refuse(routes <= set(ROUTES[backend]), "SILENT_FALLBACK",
           f"{mode} s{scale} {backend} rows on routes {sorted(map(str, routes))}")
    # r18 pass 1 (adversary bbb82791 A5): the pause row's playing lead-in is held to the row's backend and routes too
    lead_in = _presents(phase)
    refuse({p.get("backend") for p in lead_in} == {backend}
           and {p.get("route") for p in lead_in} <= set(ROUTES[backend]), "SILENT_FALLBACK",
           f"{mode} s{scale} a presentation of the phase left the row's {backend} backend or its routes")
    actual = {p.get("actual_scale") for p in presents}
    refuse(len(actual) == 1, "BAD_SCALE", f"{mode} s{scale} mixes actual scales {sorted(map(str, actual))}")
    actual = actual.pop()
    refuse(actual in SCALES and all(p.get("requested_scale") == scale for p in presents), "BAD_SCALE",
           f"{mode} s{scale} actual {actual!r}")
    reasons = {p.get("reason", "") for p in presents}
    refuse(len(reasons) == 1, "BAD_REASON", f"{mode} s{scale} mixes reasons")
    reason = reasons.pop()
    cuda = backend == "cuda"
    if actual != scale:
        refuse(cuda and actual == 1 and (scale == 8 or mode in ("seek", "pause")) and reason == DECLARED_CLAMP
               and all(p.get("route") == NO_READBACK_ROUTE for p in presents),
               "BAD_SCALE", f"{mode} s{scale} presented at {actual} without the declared CUDA clamp")
    elif cuda:
        refuse(reason == "", "BAD_REASON", f"{mode} s{scale} CUDA row carries reason {reason!r}")
    if not cuda:
        refuse(isinstance(reason, str) and reason.strip() == reason and reason not in ("", DECLARED_CLAMP),
               "SILENT_FALLBACK", f"{mode} s{scale} cpu-fallback without its own reason")
    if mode == "no-readback":
        refuse(cuda, "SILENT_FALLBACK", f"no-readback s{scale} fell back to {backend}")
        refuse(all(p.get("route") == NO_READBACK_ROUTE for p in presents), "READBACK",
               f"no-readback s{scale} left the texture no-readback route")
        refuse(all((p.get("digest") or {}).get("basis") == NO_READBACK_BASIS for p in presents), "READBACK",
               f"no-readback s{scale} digest was not computed on the GPU")
        if scale == 8:
            refuse(actual == 1, "BAD_SCALE", "no-readback s8 must present the declared 8x->1x clamp")
    digests, trace = [], []
    for p in presents:
        clip = clips_by_token.get(p.get("clip"))
        refuse(clip is not None, "CROSS_CLIP", f"serial {p.get('serial')} clip {p.get('clip')!r} is not consented")
        digests.append(_check_digest(p, clip)["sha256"])
        trace.append(_identity(p))
    # Every presentation was checked against its own clip's display size above. The row's single size is the size
    # of trace[0]'s clip (clip A for aba), which is what the scanner pins as rawc_width x rawc_height.
    first = clips_by_token[presents[0]["clip"]]
    width, height = first["display_width"], first["display_height"]
    start, end = phase["start"], phase["end"]
    processing = _counter(end, "processing_readbacks") - _counter(start, "processing_readbacks")
    capture = _counter(end, "capture_readbacks") - _counter(start, "capture_readbacks")
    refuse(processing >= 0 and capture >= 0, "BAD_EVIDENCE", f"{mode} s{scale} readback counters went backwards")
    # r14 (adversary 57fe0914 A12): each presentation on the readback route is a processing readback of this phase
    # (MainWindow.cpp notes one per readback-route presentation), so the scoped count can never be fewer
    read_back = sum(1 for p in _presents(phase) if p.get("route") == "readback")
    refuse(processing >= read_back, "READBACK", f"{mode} s{scale} presented {read_back} read-back frames but counted "
           f"{processing} processing readbacks")
    if mode == "no-readback":
        refuse(processing == 0 and capture == 0, "READBACK",
               f"no-readback s{scale} processing={processing} capture={capture}")
    chain = hashlib.sha256(("mlvapp.preview-row.v1\n" + "\n".join(
        f"{t} {d}" for t, d in zip(trace, digests))).encode("ascii")).hexdigest()
    return {"scale": scale, "mode": mode, "actual_scale": actual, "frames": len(presents),
            "cuda_frames": len(presents) if cuda else 0, "trace": trace, "display_hash": chain,
            "display_width": width, "display_height": height, "readbacks": processing, "reason": reason,
            "backend": backend, "capture_readbacks": capture, "serials": [p["serial"] for p in presents],
            "frame_digests": digests}


def _mode_rules(mode: str, phase: dict, scale: int) -> None:
    events = phase["events"]
    if mode == "seek":
        seeks = [e for e in events if e.get("kind") == "seek"]
        refuse(seeks, "MISSED_PRESENT", f"seek s{scale} has no seek request")
        pending = None
        for e in events:
            if e.get("kind") == "seek":
                refuse(pending is None, "MISSED_PRESENT", f"seek s{scale} target {pending and pending['target_frame']} "
                       "was never presented before the next seek")
                pending = e
            elif e.get("kind") == "present":
                refuse(pending is not None, "STALE_PRESENT", f"seek s{scale} serial {e['serial']} not requested by a seek")
                # r14 (adversary 57fe0914 A10): bound to the serial _phases saw last before the request, not only below it
                prior = phase.get("prior_serial", {}).get(pending.get("seq"))
                refuse(_is_int(pending.get("request_serial")) and pending["request_serial"] == prior, "STALE_PRESENT",
                       f"seek s{scale} request_serial {pending.get('request_serial')!r} is not the last presented "
                       f"serial {prior!r}")
                refuse(e["serial"] > pending["request_serial"]
                       and e.get("frame") == pending.get("target_frame"), "STALE_PRESENT",
                       f"seek s{scale} serial {e['serial']} frame {e.get('frame')} for target {pending.get('target_frame')}")
                pending = None
        refuse(pending is None, "MISSED_PRESENT", f"seek s{scale} target {pending and pending.get('target_frame')} "
               "was never presented")
    elif mode == "pause":
        idx = [i for i, e in enumerate(events) if e.get("kind") == "pause"]
        refuse(len(idx) == 1, "BAD_EVIDENCE", f"pause s{scale} needs exactly one pause")
        before = [e for e in events[:idx[0]] if e.get("kind") == "present"]
        after = [e for e in events[idx[0]:] if e.get("kind") == "present"]
        refuse(before and after, "MISSED_PRESENT", f"pause s{scale} needs presents while playing and while paused")
        frame = events[idx[0]].get("frame")
        refuse(before[-1].get("frame") == frame and all(p.get("frame") == frame for p in after), "STALE_PRESENT",
               f"pause s{scale} paused on {frame} but showed {[p.get('frame') for p in after]}")
    elif mode == "aba":
        switches = [e for e in events if e.get("kind") == "clip_open"]
        refuse(len(switches) == 2, "BAD_EVIDENCE", f"aba s{scale} needs exactly two clip switches")
        a, b = phase["clip_at_start"], switches[0].get("token")
        refuse(a is not None and b != a and switches[1].get("token") == a, "CLIP_REUSE",
               f"aba s{scale} switched {a}->{b}->{switches[1].get('token')}")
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
        refuse(pa["clip"] == pc["clip"] == a and pb["clip"] == b and pa.get("frame") == pc.get("frame"), "CLIP_REUSE",
               "aba did not return to the same frame of clip A")
        refuse(pa["digest"]["sha256"] == pc["digest"]["sha256"], "STALE_PRESENT",
               "aba return to clip A did not re-present clip A's pixels")
    elif mode == "cold":
        refuse(phase.get("index") == 0, "NOT_COLD", f"cold s{scale} is not the first phase of a fresh process")
        refuse(all(e.get("kind") not in ("seek", "clip_open") for e in events), "NOT_COLD",
               f"cold s{scale} contains a seek or a clip switch")


# r14 (adversary 57fe0914 A17): a wrong-shaped field the typed checks missed costs its session or cell as a refusal;
# assemble's public (rows, refusals) contract never raises on evidence. The text of the exception is not kept: it can
# quote an evidence value.
_SHAPE_ERRORS = (AttributeError, TypeError, KeyError, IndexError, ValueError)


def _shape_refusal(exc: BaseException, **where) -> dict:
    return dict(where, code="BAD_EVIDENCE", detail=f"BAD_EVIDENCE: wrong-shaped evidence ({type(exc).__name__})")


def _unchanged_tail(session: dict) -> None:
    seen: dict[str, str] = {}
    for ev in session["events"]:
        if ev.get("kind") != "present":
            continue
        sha = (ev.get("digest") or {}).get("sha256")
        ident = f"{ev.get('clip')}:{ev.get('frame')}"
        other = seen.setdefault(sha, ident)
        refuse(other == ident, "UNCHANGED_IMAGE", f"{session['name']} frames {other} and {ident} share one image")


def assemble(sessions: list[dict], binding: dict, host: str, clips: dict) -> tuple[list[dict], list[dict]]:
    """Return (rows, refusals). A refusal names the (scale, mode) it costs; rows hold only proven cells."""
    clips_by_token = {c["token"]: c for c in clips.values()}
    cells: dict[tuple[int, str], tuple[dict, dict] | None] = {}
    refusals: list[dict] = []
    for session in sessions:
        try:
            check_session_identity(session, binding, host, clips)
            # r14 (adversary 57fe0914 A17): _phases types every record before _unchanged_tail reads a digest
            phases = _phases(session)
            _unchanged_tail(session)
        except Refusal as r:
            refusals.append(_refusal(r, session=session["name"]))
            continue
        except _SHAPE_ERRORS as exc:
            refusals.append(_shape_refusal(exc, session=session["name"]))
            continue
        scale = session["head"]["requested_scale"]
        for i, ph in enumerate(phases):
            ph["index"] = i
            key = (scale, ph["mode"])
            if key in cells:
                refusals.append({"scale": scale, "mode": ph["mode"], "code": "DUPLICATE",
                                 "detail": f"DUPLICATE: {session['name']} repeats {ph['mode']} s{scale}"})
                cells[key] = None
                continue
            cells[key] = (session, ph)
    rows = []
    cold_by_scale: dict[int, tuple[str, dict, dict]] = {}
    for (scale, mode), cell in sorted(cells.items(), key=lambda kv: (kv[0][0], MODES.index(kv[0][1]))):
        if cell is None:
            continue
        session, ph = cell
        try:
            row = build_row(scale, mode, ph, clips_by_token)
            _mode_rules(mode, ph, scale)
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
        except Refusal as r:
            refusals.append(_refusal(r, scale=scale, mode=mode))
        except _SHAPE_ERRORS as exc:
            refusals.append(_shape_refusal(exc, scale=scale, mode=mode))
    have ={(r["scale"], r["mode"]) for r in rows}
    for scale in SCALES:
        for mode in MODES:
            if (scale, mode) not in have and not any(f.get("scale") == scale and f.get("mode") == mode
                                                     for f in refusals):
                refusals.append({"scale": scale, "mode": mode, "code": "MISSING",
                                 "detail": f"MISSING: no evidence for {mode} s{scale}"})
    return rows, refusals


# --------------------------------------------------------------------------------------------- CLI

def _win32_leaf(name: str) -> str:
    """The component Win32 opens for name: a ':stream' suffix names a stream of the same file, and trailing dots and
    spaces are dropped (r20, adversary 806ed385 A2: 'preview-reference.json.' opens and replaces the reference)."""
    return name.split(":", 1)[0].rstrip(". ").lower()


def _no_approved(path: Path) -> None:
    resolved = path.resolve()
    parts = {_win32_leaf(p) for p in path.parts} | {_win32_leaf(p) for p in resolved.parts}
    refuse("approved" not in parts, "SELF_SIGNED", "the producer never writes under an approved directory")
    # r20 (806ed385 A2): the leaf as given and as resolved (an existing file's 8.3 short name resolves to its long name)
    refuse("preview-reference.json" not in {_win32_leaf(path.name), _win32_leaf(resolved.name)}, "SELF_SIGNED",
           "the producer never writes a reference")


def _parse_clip(spec: str) -> tuple[str, str, list[Path]]:
    m = re.fullmatch(r"([AB])=([A-Z0-9-]+)=(.+)", spec)
    if not m:
        raise argparse.ArgumentTypeError("--clip takes SLOT=CLIPID=PART[|PART...], e.g. A=M16-1243=<venue parts>")
    return m.group(1), m.group(2), [Path(p) for p in m.group(3).split("|")]


def run(args, footage_table=None) -> int:
    request = args.request
    binding_path = request / "binding.json"
    refuse(binding_path.is_file(), "UNBOUND_BINARY", "request has no binding.json (run gpu_evidence.py --bind first)")
    # r14 (adversary 57fe0914 A7): a repeated key in either file is refused, never resolved to its last occurrence
    binding = loads_strict(binding_path.read_text(encoding="utf-8"))
    plan = loads_strict((request / "request.json").read_text(encoding="utf-8"))
    # r13 pass 1 (adversary 9d02f706 A7): both are objects
    refuse(isinstance(binding, dict) and isinstance(plan, dict), "BAD_EVIDENCE",
           "binding.json and request.json must each be a JSON object")
    host = plan["host"]
    refuse(isinstance(host, str) and host in HOSTS and binding.get("host") == host
           and binding.get("source") == plan["source"], "WRONG_HOST", "binding and request disagree")
    # r14 (adversary 57fe0914 A8): the binding's own values are sha256 binaries and a commit, checked before any use
    check_binding(binding)
    registry = committed_consent(args.repo)
    clips = {}
    for slot, clip_id, parts in args.clip:
        require_consent(registry, host, clip_id)
        refuse(slot not in clips, "BAD_EVIDENCE", f"slot {slot} given twice")
        verify_footage(clip_id, parts, footage_table)
        # r14 (adversary 57fe0914 A13): the header comes from bytes re-proven against the consented part 0 through the
        # one handle that reads them, never from a reopen of a name that may have been replaced since the check
        length, sha = consented_part0(clip_id, footage_table)
        clips[slot] = dict(read_verified_clip_header(parts[0], length, sha), clip_id=clip_id, slot=slot)
    refuse("A" in clips and "B" in clips and clips["A"]["clip_id"] != clips["B"]["clip_id"], "CLIP_REUSE",
           "the matrix needs two different consented clips (A and B)")
    out = args.out
    _no_approved(out)
    # r14 (adversary 57fe0914 A15): a session that does not load (truncated, malformed) is one refusal in the partial
    # matrix like any other, not an early exit that leaves an older matrix standing at --out
    sessions, load_refusals = [], []
    for p in sorted(args.evidence.glob("*.jsonl")):
        try:
            sessions.append(load_session(p))
        except Refusal as r:
            load_refusals.append(_refusal(r, session=p.name))
        except (OSError, ValueError, RecursionError) as exc:
            # r15 (adversary 3f4185a1 A5): a listed file that cannot be read (a sharing violation, a directory) or
            # parsed (an integer past Python's digit limit, nesting past the recursion limit) is one refusal in the
            # rewritten partial matrix; the exception text is not kept, since it can carry a path or an evidence value
            load_refusals.append({"session": p.name, "code": "BAD_EVIDENCE",
                                  "detail": f"BAD_EVIDENCE: {p.name} could not be loaded ({type(exc).__name__})"})
    rows, refusals = assemble(sessions, binding, host, clips)
    refusals = load_refusals + refusals
    complete = not refusals and len(rows) == len(SCALES) * len(MODES)
    doc = {"schema": OUTPUT_SCHEMA, "status": "measured" if complete else "partial", "running": False,
           "source": plan["source"], "host": host, "exe": binding["exe"], "dll": binding["dll"],
           "clips": {s: {"clip_id": c["clip_id"], "token": c["token"], "display_width": c["display_width"],
                         "display_height": c["display_height"]} for s, c in sorted(clips.items())},
           "evidence": [{"file": s["name"], "sha256": s["sha256"]} for s in sessions],
           "preview": rows, "refusals": refusals}
    out.parent.mkdir(parents=True, exist_ok=True)
    # r13 pass 1 (adversary 9d02f706 A9): staged under a name this run alone created (mkstemp: O_EXCL, unique), never
    # out.with_suffix(".tmp"), which concurrent runs, outputs differing only in suffix, and an output ending in .tmp shared
    # r14 (adversary 57fe0914 A16): a short fixed prefix, so the staging name never outgrows a destination that fits
    payload = (json.dumps(doc, indent=2) + "\n").encode("utf-8")
    fd, staged = tempfile.mkstemp(prefix=".gpm-", suffix=".staging", dir=str(out.parent))
    tmp = Path(staged)
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(payload)
        os.replace(tmp, out)
    except BaseException:
        tmp.unlink(missing_ok=True)
        raise
    # r17 (adversary 3f565770 A4, producer sibling): the staging name is checked by nobody between the close and the
    # rename, so another writer could swap its bytes in and the run would report success for them. The published file is
    # read back and must be byte-for-byte the matrix this run wrote; anything else is refused (exit 1). It is not deleted:
    # this run cannot prove whose it is.
    try:
        published = out.read_bytes()
    except OSError:
        published = None
    if published != payload:
        print("REFUSED PUBLISH_REPLACED: the file at --out is not the matrix this run wrote", file=sys.stderr)
        return 1
    for r in refusals:
        print("REFUSED " + r["detail"], file=sys.stderr)
    print(f"preview matrix: {len(rows)}/24 rows proven, status={doc['status']}")
    return 0 if complete else 1


def main(argv=None, footage_table=None) -> int:
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--request", type=Path, required=True, help="request directory with request.json and binding.json")
    p.add_argument("--evidence", type=Path, required=True, help="directory of per-session *.jsonl evidence")
    p.add_argument("--clip", type=_parse_clip, action="append", required=True,
                   help="SLOT=CLIPID=PART[|PART...] (venue-local parts, in order; content-verified before opening)")
    p.add_argument("--out", type=Path, required=True, help="output preview-matrix.json (never under approved/)")
    p.add_argument("--repo", type=Path, default=Path(__file__).resolve().parents[2])
    args = p.parse_args(argv)
    try:
        return run(args, footage_table)
    except Refusal as r:
        print("REFUSED " + _scrub(str(r)), file=sys.stderr)
        return 1
    except OSError as exc:
        # never echo the message: it would carry a venue-local footage path
        print(f"REFUSED INPUT: {type(exc).__name__} errno={exc.errno}", file=sys.stderr)
        return 1
    except (KeyError, json.JSONDecodeError, subprocess.SubprocessError) as exc:
        print(_scrub(f"REFUSED INPUT: {type(exc).__name__}: {exc}"), file=sys.stderr)
        return 1
    except (AttributeError, TypeError, IndexError, ValueError) as exc:
        # r13 pass 1 (adversary 9d02f706 A7): a wrong-shaped field the checks above did not type (an array where an
        # object or a string is read, an unhashable value) is a typed refusal, never a traceback; the message names
        # only the exception type, since its text can quote evidence values
        print(f"REFUSED BAD_EVIDENCE: wrong-shaped input ({type(exc).__name__})", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
