"""CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1: a look leg's optional look.pairedSeek.

look.pairedSeek true asks the job generator for -ContactSheetPairedSeek: after the measured Play the job seeks back to each in-pass frame and
captures it paused (capture_mode=seek, playback_path=false), published under paired-seek\\contact-sheet\\raw. The runner copies those frames to
<evidence>\\paired-seek\\contact-sheet\\raw and lists them (name + sha256) in the receipt's look.pairedSeek, so a playing (reduced recon) frame
can be compared with the same frame paused (full recon). Absent or false, the generator is not asked and look.pairedSeek is null.

The runner runs for real (offline test mode) on test_dual_venue_evidence's harness; its stub generator gains the one switch, the idiom
test_core_partition_leg.py uses. Windows-only, like the harness.
"""

from __future__ import annotations

import hashlib
import json
import re
import struct
import tempfile
import unittest
import zlib
from pathlib import Path

from tools.repo_hygiene.test_dual_venue_evidence import DV, GRADE_CORPUS_LEGS, STUB_GENERATOR, RunnerHarness, requires_windows_pwsh, run_pwsh
from tools.repo_hygiene.test_leg_play_seconds_within_clip import KNOWN_CLIP_PLAYED_FRAMES, clip_seconds, seek_frames_outside_clip, window_overruns_clip
from tools.repo_hygiene.test_playback_attr_3_cuda_behaviour import ATTRIBUTION_GENERATOR, MODULE, _run_pwsh_file, requires_pwsh

PARAMS_ANCHOR = "$AutomationSettingsDir,$GpuPreLaunches)"
PAIRED_STUB_GENERATOR = STUB_GENERATOR.replace(PARAMS_ANCHOR, "$AutomationSettingsDir,$GpuPreLaunches,[switch]$ContactSheetPairedSeek)")


def png_chunk(kind: bytes, data: bytes) -> bytes:
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)


def fixture_png(tag: bytes | str, width: int = 2, height: int = 2) -> bytes:
    """r10 forced fixture (sol r9 key B1): a well-formed PNG -- signature, IHDR, IDAT, IEND -- tagged by a tEXt chunk so each still hashes apart. The
    r6-r9 fixtures were the 8-byte signature plus a tag (no IHDR), the shape r10's image check now refuses, as it refuses a zero-byte png.
    r13 forced companion (hub r13 ruling, sol r12 key B1): the tag rode in a tEXt chunk, which the chunk allowlist now refuses (the leg writes no text
    chunk). It now rides in a pHYs chunk, the one ancillary chunk every Qt grab the leg writes carries: pixels per unit = CRC-32 of the tag (31 bits)."""
    tag = tag.encode("utf-8") if isinstance(tag, str) else tag
    rows = b"".join(b"\x00" + bytes(3 * width) for _ in range(height))
    ppu = zlib.crc32(b"fixture\x00" + tag) & 0x7FFFFFFF
    return (b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) + png_chunk(b"pHYs", struct.pack(">IIB", ppu, ppu, 1))
            + png_chunk(b"IDAT", zlib.compress(rows)) + png_chunk(b"IEND", b""))


# r7: two COMPLETE paused stills (each png with its sidecar, as the app writes a seek capture). The r1-r6 fixture -- a sidecar with no display_frame
# and a png with no sidecar -- is exactly the listless shape adversary r6 A1 showed passing; it is now a typed mismatch (PairedSeekListlessProvenanceTests).
SEEK_FRAMES = {"frame-00.json": b'{"capture_mode":"seek","playback_path":false,"display_frame":50}', "frame-00.png": fixture_png("seek-0"),
               "frame-01.json": b'{"capture_mode":"seek","playback_path":false,"display_frame":150}', "frame-01.png": fixture_png("seek-1")}


def write_in_pass_partners(artifacts: Path, count: int, frames: list[int] | None = None) -> None:
    """r8 forced fixture (adversary r8 A2): the in-pass partner of each paused still, as the app writes it (contact-sheet\\raw\\frame-<ii>.png and .json,
    capture_mode in_pass, playback_path true, display_frame 50 + 100*i). With no frame list, still i must show its partner's display_frame."""
    raw = artifacts / "artifacts" / "contact-sheet" / "raw"
    raw.mkdir(parents=True, exist_ok=True)
    for i in range(count):
        (raw / f"frame-{i:02d}.png").write_bytes(fixture_png("raw-%d" % i))
        (raw / f"frame-{i:02d}.json").write_bytes(json.dumps({"capture_mode": "in_pass", "playback_path": True, "display_frame": frames[i] if frames else 50 + 100 * i}).encode("utf-8"))


class PairedSeekSpecTests(unittest.TestCase):
    def test_the_schema_types_paired_seek_boolean_and_the_paired_legs_copy_their_cells(self) -> None:
        schema = json.loads((DV / "leg-spec.schema.json").read_text(encoding="utf-8"))
        self.assertEqual(schema["properties"]["look"]["properties"]["pairedSeek"]["type"], "boolean")
        for mode in ("fullscreen", "windowed"):
            for scale in (2, 4):
                paired = json.loads((DV / "legs" / f"m16-1243-q1-cpu-look-paired-{mode}-s{scale}.json").read_text(encoding="utf-8"))
                source = json.loads((DV / "legs" / f"m16-1243-q1-cpu-look-{mode}-s{scale}.json").read_text(encoding="utf-8"))
                self.assertNotIn("pairedSeek", source["look"], "the original cells stay unchanged")
                self.assertIs(paired["look"]["pairedSeek"], True)
                self.assertEqual(paired["legId"], f"m16-1243-q1-cpu-look-paired-{mode}-s{scale}")
                self.assertEqual(paired["card"], "CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1")
                expected = dict(source, legId=paired["legId"], card=paired["card"], look=dict(source["look"], pairedSeek=True))
                self.assertEqual(paired, expected, "legId, card and look.pairedSeek are the only differences")
                self.assertIsNone(typed_json_diff(paired, expected), "r6: and no value changed JSON type (true is not 1)")

    def test_the_runner_maps_paired_seek_inside_the_look_block_only(self) -> None:
        runner = (DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8")
        mapping = ("if ($spec.look.PSObject.Properties['pairedSeek'] -and $spec.look.pairedSeek -is [bool] -and $spec.look.pairedSeek) "
                   "{ $gen['ContactSheetPairedSeek'] = $true }")
        self.assertEqual(runner.count(mapping), 1)
        look_at = runner.index("$gen['ContactSheet'] = $true; $gen['ContactSheetFrames'] = [int]$spec.look.contactSheetFrames")
        self.assertGreater(runner.index(mapping), look_at, "the mapping sits in the look leg's block, after the contact sheet it extends")


@requires_windows_pwsh
class PairedSeekRunnerTests(RunnerHarness, unittest.TestCase):
    def setUp(self) -> None:
        self.assertEqual(STUB_GENERATOR.count(PARAMS_ANCHOR), 1, "the stub generator's param list moved")
        self.make_harness()
        self.gen.write_text(PAIRED_STUB_GENERATOR, encoding="utf-8")

    def look_spec(self, paired_seek: object | None, leg_id: str) -> Path:
        path = self.write_spec(leg_type="look", leg_id=leg_id)
        spec = json.loads(path.read_text(encoding="utf-8"))
        if paired_seek is not None:
            spec["look"]["pairedSeek"] = paired_seek
        path.write_text(json.dumps(spec), encoding="utf-8")
        return path

    def write_seek_frames(self) -> Path:
        seek = self.artifacts / "artifacts" / "paired-seek" / "contact-sheet" / "raw"
        seek.mkdir(parents=True, exist_ok=True)
        for name, data in SEEK_FRAMES.items():
            (seek / name).write_bytes(data)
        write_in_pass_partners(self.artifacts, 2)
        return seek

    def test_a_paired_seek_leg_asks_for_the_seek_frames_and_copies_them_hash_listed(self) -> None:
        self.write_artifacts(sheet=True, raw_frames=True)
        self.write_seek_frames()
        _, receipt, _ = self.run_leg("ultra-magnus", self.look_spec(True, "paired-on"), extra=["-Backend", "cpu"])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        self.assertIn("ContactSheetPairedSeek=True", self.generator_calls()[-1])
        info = receipt["look"]["pairedSeek"]
        self.assertEqual(info["count"], len(SEEK_FRAMES))
        self.assertEqual([f["name"] for f in info["files"]], sorted(SEEK_FRAMES))
        local = Path(info["path"])
        self.assertEqual(local.parts[-3:], ("paired-seek", "contact-sheet", "raw"))
        for entry in info["files"]:
            data = SEEK_FRAMES[entry["name"]]
            self.assertEqual(entry["sha256"].lower(), hashlib.sha256(data).hexdigest())
            self.assertEqual((local / entry["name"]).read_bytes(), data)
        # the in-pass frames stay where they were: the seek frames are never mixed into them
        in_pass = Path(receipt["look"]["contactSheet"]["rawFramesDir"])
        # (r8 forced fixture: the in-pass raw now holds the in-pass partner of each paused still, as the app writes it; the seek frames are still not among them)
        self.assertEqual(sorted(p.name for p in in_pass.iterdir()), ["frame-00.json", "frame-00.png", "frame-01.json", "frame-01.png"])
        self.assertFalse(any((in_pass / n).read_bytes() == d for n, d in SEEK_FRAMES.items()))

    def test_a_paired_seek_leg_whose_job_published_no_seek_frames_says_so(self) -> None:
        self.write_artifacts(sheet=True, raw_frames=True)
        _, receipt, _ = self.run_leg("ultra-magnus", self.look_spec(True, "paired-none"), extra=["-Backend", "cpu"])
        self.assertIn("ContactSheetPairedSeek=True", self.generator_calls()[-1])
        self.assertEqual(receipt["look"]["pairedSeek"]["count"], 0)
        self.assertIsNone(receipt["look"]["pairedSeek"]["path"])

    def test_absent_or_false_asks_nothing_and_records_nothing(self) -> None:
        self.write_artifacts(sheet=True, raw_frames=True)
        self.write_seek_frames()
        for value, leg_id in ((None, "paired-absent"), (False, "paired-false"), ("true", "paired-string")):
            with self.subTest(value=value):
                _, receipt, _ = self.run_leg("ultra-magnus", self.look_spec(value, leg_id), extra=["-Backend", "cpu"])
                self.assertNotIn("ContactSheetPairedSeek", self.generator_calls()[-1])
                self.assertIsNone(receipt["look"]["pairedSeek"])


def hold_exclusive(test: unittest.TestCase, path: Path) -> None:
    """Open `path` with share mode 0 (FileShare.None) until the test ends: any other open of it fails with a sharing violation."""
    import ctypes
    from ctypes import wintypes

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateFileW.restype = wintypes.HANDLE
    kernel32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    handle = kernel32.CreateFileW(str(path), 0x80000000, 0, None, 3, 0x80, None)   # GENERIC_READ, no sharing, OPEN_EXISTING
    test.assertNotEqual(handle, wintypes.HANDLE(-1).value, f"could not hold {path} (error {ctypes.get_last_error()})")
    test.addCleanup(kernel32.CloseHandle, handle)


@requires_windows_pwsh
class CollectionFailureReceiptTests(RunnerHarness, unittest.TestCase):
    """r3 (sol B1, adversary A1): a leg that ran ALWAYS ends in a typed receipt. A copy, hash or listing step of the evidence collection that
    throws (a published file held with FileShare.None, a file that vanishes or turns unreadable) ends the leg UNRESOLVED with
    `collection-failed: <step> <path> <reason>`, never a runner that exits with no receipt."""

    def setUp(self) -> None:
        self.make_harness()
        self.gen.write_text(PAIRED_STUB_GENERATOR, encoding="utf-8")

    def paired_spec(self, leg_id: str) -> Path:
        path = self.write_spec(leg_type="look", leg_id=leg_id)
        spec = json.loads(path.read_text(encoding="utf-8"))
        spec["look"]["pairedSeek"] = True
        path.write_text(json.dumps(spec), encoding="utf-8")
        return path

    def write_seek_frames(self) -> Path:
        seek = self.artifacts / "artifacts" / "paired-seek" / "contact-sheet" / "raw"
        seek.mkdir(parents=True, exist_ok=True)
        for name, data in SEEK_FRAMES.items():
            (seek / name).write_bytes(data)
        return seek

    def assert_collection_failed(self, proc, receipt, step: str, path_fragment: str) -> str:
        self.assertIsNotNone(receipt, "a collection failure must still write a receipt:\n" + proc.stdout + proc.stderr)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(receipt["outcome"], "UNRESOLVED", receipt["outcomeDetail"])
        detail = receipt["outcomeDetail"]
        self.assertTrue(detail.startswith(f"collection-failed: {step} "), detail)
        self.assertIn(path_fragment, detail)
        self.assertIn("DVE_OUTCOME=UNRESOLVED", proc.stdout)
        return detail

    def test_a_published_seek_frame_held_with_file_share_none_ends_in_a_typed_receipt(self) -> None:
        self.write_artifacts(sheet=True, raw_frames=True)
        seek = self.write_seek_frames()
        hold_exclusive(self, seek / "frame-00.png")
        proc, receipt, _ = self.run_leg("ultra-magnus", self.paired_spec("locked-seek"), extra=["-Backend", "cpu"])
        detail = self.assert_collection_failed(proc, receipt, "copy", "paired-seek")
        self.assertIn("frame-00.png", detail, "the reason names the file the copy could not read")

    def test_a_seek_frame_whose_hash_step_fails_ends_in_a_typed_receipt(self) -> None:
        # The copy succeeds; hashing the local copy throws (injected in a COPY of the runner's module, the runner itself unchanged).
        dv = self.mutated_runner([("DualVenueRunner.psm1", "function Get-DvSha256OfFile([string]$Path) {\n",
                                   "function Get-DvSha256OfFile([string]$Path) {\n    if ($Path -match 'paired-seek') { throw 'INJECTED_HASH_FAILURE' }\n")])
        self.write_artifacts(sheet=True, raw_frames=True)
        self.write_seek_frames()
        proc, receipt, _ = self.run_leg("ultra-magnus", self.paired_spec("hash-seek"), extra=["-Backend", "cpu"], dv=dv)
        detail = self.assert_collection_failed(proc, receipt, "hash", "paired-seek")
        self.assertIn("INJECTED_HASH_FAILURE", detail)

    def test_every_sibling_collection_copy_ends_in_a_typed_receipt(self) -> None:
        # The class sweep: a published smoke record, the in-pass raw frames and the composed sheet are collected the same guarded way.
        # (summary.json and the manifest are rewritten by the harness just before the leg runs, so they cannot be held from here.)
        for rel, fragment in (("smoke-stderr.txt", "smoke-stderr.txt"), ("artifacts/contact-sheet/raw/frame-00.png", "raw"), ("contact-sheet/sheet.png", "sheet.png")):
            with self.subTest(file=rel):
                self.doCleanups()
                self.make_harness()
                self.gen.write_text(PAIRED_STUB_GENERATOR, encoding="utf-8")
                self.write_artifacts(sheet=True, raw_frames=True)
                target = self.artifacts / Path(rel)
                if not target.exists():
                    target.write_bytes(b"stderr of the smoke run\n")
                hold_exclusive(self, target)
                proc, receipt, _ = self.run_leg("ultra-magnus", self.paired_spec("locked-" + target.stem.replace(".", "-")), extra=["-Backend", "cpu"])
                self.assert_collection_failed(proc, receipt, "copy", fragment)


def seek_sidecar(display_frame: int) -> bytes:
    return json.dumps({"capture_mode": "seek", "playback_path": False, "display_frame": display_frame}).encode("utf-8")


@requires_windows_pwsh
class PairedSeekFrameListTests(RunnerHarness, unittest.TestCase):
    """r3 (sol B2 tooling): look.pairedSeekFrames names the display_frames every arm's paused stills must show, so an H and a C leg compare the
    SAME frames. The runner records the requested and the reported display_frame per still and FAILS CLOSED: a still that does not report its
    requested display_frame (or is missing) turns a PASS/FAIL into a typed INVALID (PAIRED_SEEK_FRAMES_NOT_HONOURED)."""

    def setUp(self) -> None:
        self.make_harness()
        self.gen.write_text(PAIRED_STUB_GENERATOR, encoding="utf-8")

    def frame_list_spec(self, frames: object, leg_id: str, paired_seek: object = True) -> Path:
        path = self.write_spec(leg_type="look", leg_id=leg_id)
        spec = json.loads(path.read_text(encoding="utf-8"))
        spec["look"]["pairedSeek"] = paired_seek
        spec["look"]["pairedSeekFrames"] = frames
        path.write_text(json.dumps(spec), encoding="utf-8")
        return path

    def write_seek_stills(self, display_frames: list[int | None]) -> None:
        seek = self.artifacts / "artifacts" / "paired-seek" / "contact-sheet" / "raw"
        seek.mkdir(parents=True, exist_ok=True)
        for i, frame in enumerate(display_frames):
            (seek / f"frame-{i:02d}.png").write_bytes(fixture_png("seek-%d" % i))
            if frame is not None:
                (seek / f"frame-{i:02d}.json").write_bytes(seek_sidecar(frame))
        # r8 fix 2 forced fixture (adversary r8 fix-1 A2): the in-pass partners of the requested frames [50, 150], which a listed-frame still must match too
        write_in_pass_partners(self.artifacts, len(display_frames))

    def test_the_schema_types_paired_seek_frames(self) -> None:
        prop = json.loads((DV / "leg-spec.schema.json").read_text(encoding="utf-8"))["properties"]["look"]["properties"]["pairedSeekFrames"]
        self.assertEqual(prop["type"], "array")
        # (r14: the generator's -ContactSheetSeekFrames range, 0..999999999, so a committed list the generator would refuse fails schema validation too)
        self.assertEqual(prop["items"], {"type": "integer", "minimum": 0, "maximum": 999999999})
        self.assertIs(prop["uniqueItems"], True)

    def test_stills_that_report_the_requested_frames_pass_and_are_recorded(self) -> None:
        self.write_artifacts(sheet=True, raw_frames=True)
        self.write_seek_stills([50, 150])
        proc, receipt, _ = self.run_leg("ultra-magnus", self.frame_list_spec([50, 150], "list-ok"), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        info = receipt["look"]["pairedSeek"]
        self.assertEqual(info["requestedFrames"], [50, 150])
        self.assertEqual(info["reportedFrames"], [50, 150])
        self.assertIs(info["framesHonoured"], True)

    def test_a_still_at_another_frame_fails_closed(self) -> None:
        self.write_artifacts(sheet=True, raw_frames=True)
        self.write_seek_stills([50, 131])
        proc, receipt, _ = self.run_leg("ultra-magnus", self.frame_list_spec([50, 150], "list-off"), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
        self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
        self.assertIn("PAIRED_SEEK_FRAMES_NOT_HONOURED", receipt["outcomeDetail"])
        self.assertIn("frame-01 reported display_frame 131, requested 150", receipt["outcomeDetail"])
        self.assertEqual(receipt["look"]["pairedSeek"]["reportedFrames"], [50, 131])
        self.assertIs(receipt["look"]["pairedSeek"]["framesHonoured"], False)

    def test_missing_stills_or_sidecars_fail_closed(self) -> None:
        for stills, leg_id, needle in (([50, None], "list-nosidecar", "frame-01 reported no display_frame"),
                                       (None, "list-nostills", "frame-00 reported no display_frame")):
            with self.subTest(case=leg_id):
                self.doCleanups()
                self.make_harness()
                self.gen.write_text(PAIRED_STUB_GENERATOR, encoding="utf-8")
                self.write_artifacts(sheet=True, raw_frames=True)
                if stills is not None:
                    self.write_seek_stills(stills)
                proc, receipt, _ = self.run_leg("ultra-magnus", self.frame_list_spec([50, 150], leg_id), extra=["-Backend", "cpu"])
                self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn(needle, receipt["outcomeDetail"])

    def test_a_malformed_frame_list_is_refused_before_anything_runs(self) -> None:
        for frames, paired, leg_id in (([50, 150], False, "bad-notpaired"), ([50], True, "bad-count"), ([50, 50], True, "bad-dupe"),
                                       ([50, -1], True, "bad-negative"), ("50,150", True, "bad-type")):
            with self.subTest(case=leg_id):
                proc, receipt, submitted = self.run_leg("ultra-magnus", self.frame_list_spec(frames, leg_id, paired), extra=["-Backend", "cpu"])
                self.assertNotEqual(proc.returncode, 0)
                self.assertIn("DVE_LEG_SPEC_INVALID", proc.stdout + proc.stderr)
                self.assertIn("pairedSeekFrames", proc.stdout + proc.stderr)
                self.assertEqual(submitted, [], "nothing is submitted")
                self.assertEqual(self.generator_calls(), [], "nothing is generated")


    def test_a_sidecar_replaced_after_it_was_hash_listed_cannot_pass(self) -> None:
        # r5 (sol r4 B2): frame-01.json is hash-listed showing 131, then replaced on disk (between the hash step and the read) by one showing 150.
        # The runner must not report 150 under 131's hash: the bytes it interprets are the hash-listed bytes, or the still fails closed.
        replaced = ("if ($null -ne $seekLocal) { [IO.File]::WriteAllBytes((Join-Path $seekLocal 'frame-01.json'), [Text.Encoding]::UTF8.GetBytes('"
                    + seek_sidecar(150).decode("utf-8") + "')) }")
        dv = self.mutated_runner([("Invoke-VenueLeg.ps1", SEEK_INFO_ANCHOR, SEEK_INFO_ANCHOR + "        " + replaced + "\n")])
        self.write_artifacts(sheet=True, raw_frames=True)
        self.write_seek_stills([50, 131])
        proc, receipt, _ = self.run_leg("ultra-magnus", self.frame_list_spec([50, 150], "list-swap"), extra=["-Backend", "cpu"], dv=dv)
        self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
        info = receipt["look"]["pairedSeek"]
        listed = {f["name"]: f["sha256"].lower() for f in info["files"]}
        self.assertEqual(listed["frame-01.json"], hashlib.sha256(seek_sidecar(131)).hexdigest(), "the listing hashed the sidecar showing 131")
        self.assertNotEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
        self.assertIn("PAIRED_SEEK_FRAMES_NOT_HONOURED", receipt["outcomeDetail"])
        self.assertIs(info["framesHonoured"], False)
        self.assertNotEqual(info["reportedFrames"][1], 150, "a frame read from bytes that are not the hash-listed ones is never reported")


SEEK_INFO_ANCHOR = "        $pairedSeekInfo = [ordered]@{ path = $seekLocal; count = $seekFiles.Count; files = $seekFiles }\n"
QUALITY_STUB_GENERATOR = STUB_GENERATOR.replace(PARAMS_ANCHOR, "$AutomationSettingsDir,$GpuPreLaunches,[switch]$ContactSheetPairedSeek,$QualityMode)")


@requires_windows_pwsh
class ControlContainerShapeTests(RunnerHarness, unittest.TestCase):
    """r5 (sol r4 B1): a control container the runner reads members of (look, generatorArgs, acceptedEffectiveScale, timeouts, criteria) that is
    present but not ONE JSON object is refused before anything is generated or submitted, typed (DVE_LEG_SPEC_INVALID) and naming the field.
    An array of objects read through PowerShell's member enumeration for direct members but had no PSObject property for the presence checks,
    so look=[{...pairedSeek...}] and generatorArgs=[{"qualityMode":"hq"}] silently dropped their controls."""

    def setUp(self) -> None:
        self.make_harness()
        self.gen.write_text(QUALITY_STUB_GENERATOR, encoding="utf-8")

    def spec_with(self, leg_type: str, leg_id: str, **fields: object) -> Path:
        path = self.write_spec(leg_type=leg_type, leg_id=leg_id)
        spec = json.loads(path.read_text(encoding="utf-8"))
        spec.update(fields)
        path.write_text(json.dumps(spec), encoding="utf-8")
        return path

    def assert_refused(self, spec: Path, field: str) -> None:
        proc, receipt, submitted = self.run_leg("ultra-magnus", spec, extra=["-Backend", "cpu"])
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        self.assertIn(f"DVE_LEG_SPEC_INVALID {field} must be a single JSON object", out)
        self.assertIsNone(receipt, "a refused spec writes no receipt (like every other DVE_LEG_SPEC_INVALID)")
        self.assertEqual(submitted, [], "nothing is submitted")
        self.assertEqual(self.generator_calls(), [], "nothing is generated")

    def test_sols_array_shaped_look_is_refused(self) -> None:
        look = [{"contactSheetFrames": 2, "lookFlavor": "classic", "pairedSeek": True, "pairedSeekFrames": [50, 150]}]
        self.assert_refused(self.spec_with("look", "arr-look", look=look), "look")

    def test_sols_array_shaped_generator_args_is_refused(self) -> None:
        self.assert_refused(self.spec_with("speed", "arr-gen", generatorArgs=[{"qualityMode": "hq"}]), "generatorArgs")

    def test_every_sibling_container_that_is_not_one_object_is_refused(self) -> None:
        for field, value, leg_type in (("look", None, "look"), ("look", "classic", "look"), ("generatorArgs", None, "speed"), ("generatorArgs", [], "speed"),
                                       ("acceptedEffectiveScale", [{"cuda": 1}], "speed"), ("timeouts", [{"queueWaitSec": 60, "extraClaimedWaitSec": 60}], "speed"),
                                       ("criteria", [{"acceptance": {"cpu": []}}], "speed")):
            with self.subTest(field=field, value=value):
                self.gen_log.write_text("", encoding="utf-8")
                self.assert_refused(self.spec_with(leg_type, f"shape-{field}-{type(value).__name__}", **{field: value}), field)

    def test_a_one_element_array_root_is_refused(self) -> None:
        # r6 (fable r5 key hardening, adversary r5 A4): ConvertFrom-Json enumerated a top-level array, so [{<valid spec>}] arrived as the inner object.
        path = self.write_spec(leg_type="look", leg_id="root-array")
        path.write_text(json.dumps([json.loads(path.read_text(encoding="utf-8"))]), encoding="utf-8")
        self.assert_refused(path, "the leg spec")

    def test_object_shaped_controls_still_reach_the_generator(self) -> None:
        self.write_artifacts(sheet=True, raw_frames=True)
        look = {"contactSheetFrames": 2, "lookFlavor": "classic", "pairedSeek": True}
        proc, receipt, _ = self.run_leg("ultra-magnus", self.spec_with("look", "obj-ok", look=look, generatorArgs={"qualityMode": "hq"}), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
        call = self.generator_calls()[-1]
        self.assertIn("ContactSheetPairedSeek=True", call)
        self.assertIn("QualityMode=hq", call)
        self.assertIn("ContactSheetFrames=2", call)


BOOL_SWITCHES = ("forceLookAssist", "corePartitionTelemetry", "disableLookAssist", "presentTrace", "firstPresentCapture", "warmReuseMissDump", "unpaced",
                 "disablePrepPointwiseFast", "prepConflatedMove", "utilSample", "disableReconReleaseDeferred", "dueWakeDeliveryPost", "midPlayWindowToggles")   # every generatorArgs member leg-spec.schema.json types as a boolean (prepConflatedMove: const true)


@requires_windows_pwsh
class GeneratorArgsBooleanStrictnessTests(RunnerHarness, unittest.TestCase):
    """DUAL-VENUE-RUNNER-BOOL-ARGS-STRICT-1: a generatorArgs switch is a JSON boolean or the leg spec is refused (DVE_LEG_SPEC_INVALID), before anything
    is generated or submitted. Invoke-VenueLeg read seven of the ten with a plain [bool] cast, so any non-empty string was true: "disableLookAssist": "false"
    turned Look Assist OFF (the owner's 2026-10-20 objection, hub rule D4b). Fixed once, in the shape predicate the leg and the lease batch's preflight share."""

    def predicate(self, name: str, raw_json: str) -> str:
        script = ("$spec = $env:DVE_SPEC_JSON | ConvertFrom-Json -NoEnumerate\n"
                  "$r = Get-DvLegSpecShapeRefusal -Spec $spec\n"
                  "Write-Output ('REFUSAL=' + $r)")
        # displayMode windowed: midPlayWindowToggles true is refused on any other display mode (VENUE-LEG-FULLSCREEN-TOGGLE-DURING-PLAY-1 adversary A4), a refusal this
        # strictness test is not about; no other switch reads displayMode
        spec = '{"schema":"mlv-app/dual-venue-leg/v1","legType":"speed","displayMode":"windowed","generatorArgs":{"%s":%s}}' % (name, raw_json)
        if name == "midPlayWindowToggles":
            # VENUE-LEG-FULLSCREEN-TOGGLE-DURING-PLAY-1 r12 (fable r11 note): a requested leg is refused unless its criteria bind the five toggle scalars for every
            # backend it names (WINDOW_TOGGLES_CRITERIA_UNBOUND), another refusal this strictness test is not about, so the spec carries a complete binding
            rows = [{"metric": m, "op": "eq", "value": 4} for m in ("windowTogglesRequested", "windowTogglesDriven", "windowTogglesKeptPlaying", "windowTogglesAdvanced")]
            rows.append({"metric": "windowToggleEvidenceReason", "op": "eq", "value": "ok"})
            spec_obj = json.loads('{"schema":"mlv-app/dual-venue-leg/v1","legType":"speed","displayMode":"windowed"}')
            spec_obj.update({"backends": ["cuda"], "criteria": {"acceptance": {"cuda": rows}, "supplementary": {"cuda": rows}}})
            spec = json.dumps(spec_obj)[:-1] + ',"generatorArgs":{"%s":%s}}' % (name, raw_json)
        proc = run_pwsh(["-Command", f"Import-Module '{DV / 'DualVenueRunner.psm1'}' -Force\n" + script], env_extra={"DVE_SPEC_JSON": spec})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return next(l for l in proc.stdout.splitlines() if l.startswith("REFUSAL="))[len("REFUSAL="):]

    def test_a_non_boolean_switch_is_refused_naming_the_field_for_every_boolean_switch(self) -> None:
        for name in BOOL_SWITCHES:
            for raw in ('"false"', '"true"', '"yes"', '0', '1', 'null', '[]', '{}'):
                with self.subTest(name=name, value=raw):
                    refusal = self.predicate(name, raw)
                    self.assertIn(f"generatorArgs.{name} must be JSON true or false", refusal)

    def test_json_true_and_false_are_not_refused(self) -> None:
        for name in BOOL_SWITCHES:
            for raw in ("true", "false"):
                with self.subTest(name=name, value=raw):
                    self.assertEqual(self.predicate(name, raw), "")

    def test_the_shape_check_covers_every_boolean_the_schema_declares(self) -> None:
        props = json.loads((DV / "leg-spec.schema.json").read_text(encoding="utf-8"))["properties"]["generatorArgs"]["properties"]
        declared = sorted(k for k, v in props.items() if v.get("type") == "boolean" or isinstance(v.get("const"), bool))
        self.assertEqual(declared, sorted(BOOL_SWITCHES), "a new boolean generatorArgs member must be added to BOOL_SWITCHES and to the shape predicate")

    def test_the_leg_refuses_a_string_switch_before_generating_or_submitting(self) -> None:
        self.make_harness()
        for name, value in (("disableLookAssist", "false"), ("unpaced", "true"), ("forceLookAssist", "false"), ("utilSample", "true")):
            with self.subTest(name=name):
                self.gen_log.write_text("", encoding="utf-8")
                path = self.write_spec(leg_type="speed", leg_id=f"str-{name}")
                spec = json.loads(path.read_text(encoding="utf-8"))
                spec["generatorArgs"] = {name: value}
                path.write_text(json.dumps(spec), encoding="utf-8")
                proc, receipt, submitted = self.run_leg("ultra-magnus", path, extra=["-Backend", "cpu"])
                out = proc.stdout + proc.stderr
                self.assertNotEqual(proc.returncode, 0, out)
                self.assertIn(f"DVE_LEG_SPEC_INVALID generatorArgs.{name} must be JSON true or false", out)
                self.assertIsNone(receipt)
                self.assertEqual(submitted, [])
                self.assertEqual(self.generator_calls(), [])


FINAL_COMPLETE_ANCHOR = "\nComplete-Receipt $outcome $detail\n"


@requires_windows_pwsh
class FinalValidationIoReceiptTests(RunnerHarness, unittest.TestCase):
    """r5 (sol r4 B4, Dot 4f978e0b): the receipt writer RE-READS the hashed evidence to validate a PASS/FAIL. A read that throws there (summary.json
    held with FileShare.None after collection) is an evidence-validation I/O failure: the leg ends in a typed UNRESOLVED receipt
    (`evidence-validation-io: <path> <reason>`), never exit 2 with no receipt. A receipt DESTINATION that cannot be written stays DVE_RECEIPT_WRITE_FAILED, exit 2."""

    def setUp(self) -> None:
        self.make_harness()
        self.gen.write_text(PAIRED_STUB_GENERATOR, encoding="utf-8")

    def look_spec(self, leg_id: str) -> Path:
        return self.write_spec(leg_type="look", leg_id=leg_id)

    def test_summary_held_with_file_share_none_at_final_validation_ends_in_a_typed_receipt(self) -> None:
        hold = "\n$script:dvTestHold = [IO.File]::Open((Join-Path $evidenceDir 'summary.json'), [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::None)"
        dv = self.mutated_runner([("Invoke-VenueLeg.ps1", FINAL_COMPLETE_ANCHOR, hold + FINAL_COMPLETE_ANCHOR)])
        self.write_artifacts(sheet=True, raw_frames=True)
        proc, receipt, _ = self.run_leg("ultra-magnus", self.look_spec("final-io"), extra=["-Backend", "cpu"], dv=dv)
        out = proc.stdout + proc.stderr
        self.assertNotIn("DVE_RECEIPT_WRITE_FAILED", out)
        self.assertEqual(proc.returncode, 0, out)
        self.assertIsNotNone(receipt, "an evidence read failure at final validation must still write a receipt:\n" + out)
        self.assertEqual(receipt["outcome"], "UNRESOLVED", receipt["outcomeDetail"])
        detail = receipt["outcomeDetail"]
        self.assertTrue(detail.startswith("evidence-validation-io: "), detail)
        self.assertIn("summary.json", detail)
        self.assertIn("the job result was PASS", detail)
        self.assertIn("DVE_OUTCOME=UNRESOLVED", proc.stdout)

    def test_the_unheld_control_still_passes(self) -> None:
        self.write_artifacts(sheet=True, raw_frames=True)
        proc, receipt, _ = self.run_leg("ultra-magnus", self.look_spec("final-ok"), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])

    def test_a_receipt_destination_that_cannot_be_written_stays_exit_2(self) -> None:
        anchor = "    $stream = [IO.File]::Open($path, [IO.FileMode]::CreateNew"
        dv = self.mutated_runner([("DualVenueRunner.psm1", anchor, "    throw 'INJECTED_DESTINATION_FAILURE'\n" + anchor)])
        self.write_artifacts(sheet=True, raw_frames=True)
        proc, receipt, _ = self.run_leg("ultra-magnus", self.look_spec("dest-fail"), extra=["-Backend", "cpu"], dv=dv)
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertIn("DVE_RECEIPT_WRITE_FAILED INJECTED_DESTINATION_FAILURE", proc.stdout)
        self.assertIsNone(receipt)


PAIRED_PUBLISH = "-SourceDir (Join-Path $Work 'contact-sheet-seek') -PubRoot (Join-Path $Pub 'paired-seek'))"


def paired_seek_publish_region() -> str:
    """The job's CONTACT-SHEET-PLAYBACK-PARITY-1 region that publishes the paired seek frames, verbatim."""
    text = ATTRIBUTION_GENERATOR.read_text(encoding="utf-8")
    at = text.index(PAIRED_PUBLISH)
    start = text.rindex("# CONTACT-SHEET-PLAYBACK-PARITY-1 >>>", 0, at)
    end = text.index("# CONTACT-SHEET-PLAYBACK-PARITY-1 <<<", at)
    return text[start:end]


@requires_pwsh
class PairedSeekPublishTests(unittest.TestCase):
    """Adversary A1 (r1 pass on 4d446b3d): the job publishes the seek frames with -PubRoot $Pub\\paired-seek, a directory nothing had
    created, and New-AttrCudaDirectory refuses a missing parent (ATTRCUDA_DIR_PARENT_MISSING), so every paired-seek leg lost its paused
    frames. The job's own bracketed region now creates $Pub\\paired-seek when there are seek frames to publish. The region runs here
    verbatim, against the real module, on a fresh $Pub (the spliced module text, and so the default job's bytes, are unchanged)."""

    def run_region(self, with_frames: bool, paired_seek: bool = True) -> tuple[object, Path]:
        tmp = tempfile.TemporaryDirectory(prefix="paired-seek-publish-")
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        work = root / "work"
        work.mkdir()
        if with_frames:
            (work / "contact-sheet-seek").mkdir()
            for name, data in SEEK_FRAMES.items():
                (work / "contact-sheet-seek" / name).write_bytes(data)
        pub = root / "pub"
        pub.mkdir()
        script = root / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{MODULE}' -Force\n"
            f"$Work = '{work}'\n$Pub = '{pub}'\n$ContactSheetEnabled = $true\n"
            f"$ContactSheetPairedSeek = ${'true' if paired_seek else 'false'}\n"
            + paired_seek_publish_region() + "\nWrite-Output 'REGION_DONE'\n",
            encoding="utf-8",
        )
        return _run_pwsh_file(script), pub

    def test_the_region_publishes_seek_frames_into_a_fresh_pub(self) -> None:
        proc, pub = self.run_region(with_frames=True)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("REGION_DONE", proc.stdout)
        raw = pub / "paired-seek" / "contact-sheet" / "raw"
        for name, data in SEEK_FRAMES.items():
            self.assertEqual((raw / name).read_bytes(), data)

    def test_no_seek_frames_or_paired_seek_off_creates_nothing(self) -> None:
        for with_frames, paired_seek in ((False, True), (True, False)):
            with self.subTest(with_frames=with_frames, paired_seek=paired_seek):
                proc, pub = self.run_region(with_frames=with_frames, paired_seek=paired_seek)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertFalse((pub / "paired-seek").exists())


SEEK_PNG = "(Join-Path $evidenceDir 'paired-seek\\contact-sheet\\raw\\frame-01.png')"
SEEK_JSON = "(Join-Path $evidenceDir 'paired-seek\\contact-sheet\\raw\\frame-01.json')"
PNG_MUTATIONS = (("deleted", f"Remove-Item -LiteralPath {SEEK_PNG}"),
                 ("replaced", f"[IO.File]::WriteAllBytes({SEEK_PNG}, [byte[]](1, 2, 3))"),
                 ("truncated", f"[IO.File]::WriteAllBytes({SEEK_PNG}, [byte[]]::new(0))"))


class PairedStillsHarness(RunnerHarness):
    """The paired-still fixtures the r6 tests share (a mixin: it holds no tests of its own)."""

    def setUp(self) -> None:
        self.make_harness()
        self.gen.write_text(PAIRED_STUB_GENERATOR, encoding="utf-8")

    def paired_spec(self, leg_id: str, frames: list[int] | None = (50, 150)) -> Path:
        path = self.write_spec(leg_type="look", leg_id=leg_id)
        spec = json.loads(path.read_text(encoding="utf-8"))
        spec["look"]["pairedSeek"] = True
        if frames is not None:
            spec["look"]["pairedSeekFrames"] = list(frames)
        path.write_text(json.dumps(spec), encoding="utf-8")
        return path

    def write_seek_stills(self, sidecars: list[bytes]) -> None:
        seek = self.artifacts / "artifacts" / "paired-seek" / "contact-sheet" / "raw"
        seek.mkdir(parents=True, exist_ok=True)
        for i, sidecar in enumerate(sidecars):
            (seek / f"frame-{i:02d}.png").write_bytes(fixture_png("seek-%d" % i))
            (seek / f"frame-{i:02d}.json").write_bytes(sidecar)
        write_in_pass_partners(self.artifacts, len(sidecars))

    def fresh(self) -> None:
        self.doCleanups()
        self.make_harness()
        self.gen.write_text(PAIRED_STUB_GENERATOR, encoding="utf-8")


@requires_windows_pwsh
class PairedSeekStillBytesTests(PairedStillsHarness, unittest.TestCase):
    """r6 (adversary A2, Dot 5c6bcd98, sol r5 key B1): a paused still counts only when BOTH its listed files -- the png as well as its sidecar -- are
    read back and hash to the sha256 the listing recorded. r5 took the png's presence from the cached listing, so a png deleted, replaced or truncated
    after the listing still left framesHonoured=true. And the receipt writer's final validation re-derives the paired-seek block from the files, so a
    paired file removed or replaced AFTER collection cannot leave a PASS either."""

    def run_mutated(self, leg_id: str, anchor: str, statement: str, before: bool = False, frames: list[int] | None = (50, 150)):
        new = ("\n" + statement + anchor) if before else (anchor + "        " + statement + "\n")
        dv = self.mutated_runner([("Invoke-VenueLeg.ps1", anchor, new)])
        self.write_artifacts(sheet=True, raw_frames=True)
        self.write_seek_stills([seek_sidecar(50), seek_sidecar(150)])
        proc, receipt, _ = self.run_leg("ultra-magnus", self.paired_spec(leg_id, frames), extra=["-Backend", "cpu"], dv=dv)
        self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
        return receipt

    def test_a_png_deleted_replaced_or_truncated_after_the_listing_is_not_honoured(self) -> None:
        for case, statement in PNG_MUTATIONS:
            with self.subTest(case=case):
                self.fresh()
                receipt = self.run_mutated(f"png-{case}", SEEK_INFO_ANCHOR, statement)
                info = receipt["look"]["pairedSeek"]
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn("PAIRED_SEEK_FRAMES_NOT_HONOURED", receipt["outcomeDetail"])
                self.assertIs(info["framesHonoured"], False)
                self.assertTrue(any("frame-01.png" in m for m in info["frameMismatches"]), info["frameMismatches"])
                self.assertIn("frame-01.png", receipt["outcomeDetail"], "the mismatch names the file")

    def test_the_unchanged_control_passes(self) -> None:
        receipt = self.run_mutated("png-control", SEEK_INFO_ANCHOR, "$null = 0")
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        self.assertIs(receipt["look"]["pairedSeek"]["framesHonoured"], True)
        self.assertEqual(receipt["look"]["pairedSeek"]["frameMismatches"], [])

    def test_a_paired_file_removed_or_replaced_after_collection_is_not_a_usable_pass(self) -> None:
        # The frame verdict was taken from intact files; the mutation runs just before the receipt is written, so only final validation can see it.
        replaced_sidecar = f"[IO.File]::WriteAllBytes({SEEK_JSON}, [Text.Encoding]::UTF8.GetBytes('" + seek_sidecar(131).decode("utf-8") + "'))"
        for case, statement, frames in (("png-removed", f"Remove-Item -LiteralPath {SEEK_PNG}", (50, 150)),
                                        ("png-replaced", f"[IO.File]::WriteAllBytes({SEEK_PNG}, [byte[]](1, 2, 3))", (50, 150)),
                                        ("sidecar-replaced", replaced_sidecar, (50, 150)),
                                        ("png-removed-no-frame-list", f"Remove-Item -LiteralPath {SEEK_PNG}", None)):
            with self.subTest(case=case):
                self.fresh()
                receipt = self.run_mutated(f"final-{case}", FINAL_COMPLETE_ANCHOR, statement, before=True, frames=frames)
                self.assertNotEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn("the receipt writer refuses it", receipt["outcomeDetail"])
                self.assertIn("PAIRED_SEEK", receipt["outcomeDetail"])
                self.assertIn("frame-01", receipt["outcomeDetail"])

    def test_the_final_validation_control_passes(self) -> None:
        for frames in ((50, 150), None):
            with self.subTest(frames=frames):
                self.fresh()
                receipt = self.run_mutated("final-control" + ("" if frames else "-nolist"), FINAL_COMPLETE_ANCHOR, "$null = 0", before=True, frames=frames)
                self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])


def provenance_sidecar(display_frame: int, **fields: object) -> bytes:
    side = {"capture_mode": "seek", "playback_path": False, "display_frame": display_frame}
    for key, value in fields.items():
        if value is KeyError:
            side.pop(key)
        else:
            side[key] = value
    return json.dumps(side).encode("utf-8")


@requires_windows_pwsh
class PairedSeekProvenanceTests(PairedStillsHarness, unittest.TestCase):
    """r6 (adversary A3, sol r5 key B2): a paused still counts only when its sidecar says it was captured PAUSED through the full reconstruction path,
    exactly as the app writes a seek capture (capture_mode "seek", playback_path false). An in-pass (playing) frame published as a paired still, or a
    sidecar that does not say, is a typed mismatch naming the still, never a same-frame comparison."""

    def run_with_sidecars(self, leg_id: str, sidecars: list[bytes]):
        self.write_artifacts(sheet=True, raw_frames=True)
        self.write_seek_stills(sidecars)
        proc, receipt, _ = self.run_leg("ultra-magnus", self.paired_spec(leg_id), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
        return receipt

    def test_a_still_not_captured_paused_through_the_full_path_is_not_honoured(self) -> None:
        for case, fields in (("in-pass", {"capture_mode": "in_pass", "playback_path": True}), ("playing-seek", {"playback_path": True}),
                             ("in-pass-mode", {"capture_mode": "in_pass"}), ("no-mode", {"capture_mode": KeyError}),
                             ("no-path", {"playback_path": KeyError}), ("string-path", {"playback_path": "false"}),
                             ("case-mode", {"capture_mode": "Seek"})):
            with self.subTest(case=case):
                self.fresh()
                receipt = self.run_with_sidecars(f"prov-{case}", [provenance_sidecar(50, **fields), provenance_sidecar(150, **fields)])
                info = receipt["look"]["pairedSeek"]
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn("PAIRED_SEEK_FRAMES_NOT_HONOURED", receipt["outcomeDetail"])
                self.assertIs(info["framesHonoured"], False)
                self.assertTrue(any(m.startswith("frame-00") and "capture_mode" in m for m in info["frameMismatches"]), info["frameMismatches"])

    def test_the_seek_paused_control_passes(self) -> None:
        receipt = self.run_with_sidecars("prov-control", [provenance_sidecar(50), provenance_sidecar(150)])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])


SHIPPED_LISTLESS_SPEC = DV / "legs" / "m16-1243-q1-cpu-look-paired-windowed-s2.json"
# r7: the collection-time verdict replaced by one that claims every still honoured, so only the receipt writer's final validation can catch a bad still.
# r8 forced fixture: the param list gains $StillCount and $InPassFiles, which the runner now passes (a splatted key the stub does not declare throws).
LYING_VERDICT = ("        function Get-DvPairedSeekVerdict { param($SeekDir, $Files, $RequestedFrames, $StillCount, $InPassFiles) "
                 "[pscustomobject]@{ reportedFrames = @(50, 150); framesHonoured = $true; frameMismatches = @() } }\n")
LISTLESS_BAD_SIDECARS = (("a-in-pass", {"capture_mode": "in_pass"}), ("b-playing", {"playback_path": True}),
                         ("c-no-mode", {"capture_mode": KeyError}), ("d-no-path", {"playback_path": KeyError}),
                         ("e-string-path", {"playback_path": "false"}))


@requires_windows_pwsh
class PairedSeekListlessProvenanceTests(PairedStillsHarness, unittest.TestCase):
    """r7 (adversary r6 A1, Dot 6558329764, sol r6 key B1): paused provenance is validated for EVERY look.pairedSeek leg, not only one that names
    look.pairedSeekFrames. The four shipped paired legs name no frame list; r6 ran Get-DvPairedSeekVerdict only when frames were listed, both at
    collection (Invoke-VenueLeg) and at final validation (Test-DvReceiptValid), so an in-pass (playing) still, or a sidecar that does not say how it
    was captured, kept a PASS. Every collected still now needs a sidecar with capture_mode "seek" and boolean playback_path false; the frame list
    stays an additional check. The leg's look block is the shipped spec's (no pairedSeekFrames), with the harness's two frames and classic flavour."""

    def listless_spec(self, leg_id: str) -> Path:
        shipped = json.loads(SHIPPED_LISTLESS_SPEC.read_text(encoding="utf-8"))
        self.assertNotIn("pairedSeekFrames", shipped["look"], "the shipped paired leg names no frame list: the shape under test")
        path = self.write_spec(leg_type="look", leg_id=leg_id)
        spec = json.loads(path.read_text(encoding="utf-8"))
        spec["look"] = dict(shipped["look"], contactSheetFrames=2, lookFlavor="classic")
        path.write_text(json.dumps(spec), encoding="utf-8")
        return path

    def run_listless(self, leg_id: str, sidecars: list[bytes] | None, lying_collection: bool = False):
        runner = {"dv": self.mutated_runner([("Invoke-VenueLeg.ps1", SEEK_INFO_ANCHOR, SEEK_INFO_ANCHOR + LYING_VERDICT)])} if lying_collection else {}
        self.write_artifacts(sheet=True, raw_frames=True)
        if sidecars is not None:
            self.write_seek_stills(sidecars)
        proc, receipt, _ = self.run_leg("ultra-magnus", self.listless_spec(leg_id), extra=["-Backend", "cpu"], **runner)
        self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
        return receipt

    def test_a_listless_still_not_captured_paused_is_not_a_pass_at_collection(self) -> None:
        for case, fields in LISTLESS_BAD_SIDECARS:
            with self.subTest(case=case):
                self.fresh()
                receipt = self.run_listless(f"ll-{case}", [provenance_sidecar(50, **fields), provenance_sidecar(150, **fields)])
                self.assertNotIn(receipt["outcome"], ("PASS", "ADVISORY"), receipt["outcomeDetail"])
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn("PAIRED_SEEK_FRAMES_NOT_HONOURED", receipt["outcomeDetail"])
                info = receipt["look"]["pairedSeek"]
                self.assertIs(info["framesHonoured"], False)
                self.assertTrue(any("frame-00.json" in m and "capture_mode" in m for m in info["frameMismatches"]), info["frameMismatches"])

    def test_a_listless_still_not_captured_paused_is_not_a_pass_at_final_validation(self) -> None:
        # The collection-time verdict lies (honoured); the receipt writer re-derives the block from the files and refuses it.
        for case, fields in LISTLESS_BAD_SIDECARS:
            with self.subTest(case=case):
                self.fresh()
                receipt = self.run_listless(f"llf-{case}", [provenance_sidecar(50, **fields), provenance_sidecar(150, **fields)], lying_collection=True)
                self.assertNotIn(receipt["outcome"], ("PASS", "ADVISORY"), receipt["outcomeDetail"])
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn("the receipt writer refuses it", receipt["outcomeDetail"])
                self.assertIn("PAIRED_SEEK_FRAMES_NOT_HONOURED", receipt["outcomeDetail"])
                self.assertIn("frame-00.json", receipt["outcomeDetail"])

    def test_listless_malformed_or_absent_stills_are_not_a_pass(self) -> None:
        # sol r6 key: a hash-matching sidecar that is not JSON; a png whose sidecar was never published; a paired leg that collected no still at all.
        for case, sidecars, needle in (("g-malformed", [b"{", provenance_sidecar(150)], "frame-00"),
                                       ("h-no-stills", None, "no paused still")):
            for lying in (False, True):
                with self.subTest(case=case, final_validation=lying):
                    self.fresh()
                    receipt = self.run_listless(f"ll{'f' if lying else ''}-{case}", sidecars, lying_collection=lying)
                    self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                    self.assertIn("PAIRED_SEEK_FRAMES_NOT_HONOURED", receipt["outcomeDetail"])
                    self.assertIn(needle, receipt["outcomeDetail"])
        self.fresh()
        self.write_artifacts(sheet=True, raw_frames=True)
        seek = self.artifacts / "artifacts" / "paired-seek" / "contact-sheet" / "raw"
        seek.mkdir(parents=True, exist_ok=True)
        (seek / "frame-00.png").write_bytes(fixture_png("seek-0"))
        (seek / "frame-00.json").write_bytes(provenance_sidecar(50))
        (seek / "frame-01.png").write_bytes(fixture_png("seek-1"))
        proc, receipt, _ = self.run_leg("ultra-magnus", self.listless_spec("ll-no-sidecar"), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
        self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
        self.assertIn("frame-01.json", receipt["outcomeDetail"])

    def test_the_paused_listless_control_passes(self) -> None:
        for lying in (False, True):
            with self.subTest(final_validation=lying):
                self.fresh()
                receipt = self.run_listless("ll-control" + ("-f" if lying else ""), [provenance_sidecar(50), provenance_sidecar(150)], lying_collection=lying)
                self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
                info = receipt["look"]["pairedSeek"]
                self.assertIs(info["framesHonoured"], True)
                self.assertEqual(info["frameMismatches"], [])
                self.assertNotIn("requestedFrames", info, "no frame list was requested")

    def test_the_listed_frame_control_passes(self) -> None:
        self.write_artifacts(sheet=True, raw_frames=True)
        self.write_seek_stills([provenance_sidecar(50), provenance_sidecar(150)])
        proc, receipt, _ = self.run_leg("ultra-magnus", self.paired_spec("ll-listed-control"), extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        self.assertEqual(receipt["look"]["pairedSeek"]["requestedFrames"], [50, 150])


PREFLIGHT_PROBE = r"""
$ErrorActionPreference = 'Stop'
Import-Module (Join-Path $args[0] 'DualVenueRunner.psm1') -Force
# R2-NARROW-1 r5 (CI red on 42b0c117, adversary-7c5bfe86.json A7): Get-LegSpecRefusal calls Get-VenuePlannedLegType, which the batch script gets from the VenueChain module it imports at its top (Invoke-VenueLeaseBatch.ps1:272); the probe loads only the script's functions, so it imports the module the same way
Import-Module (Join-Path $args[0] 'VenueChain.psm1') -Force -DisableNameChecking
$ast =[System.Management.Automation.Language.Parser]::ParseFile((Join-Path $args[0] 'Invoke-VenueLeaseBatch.ps1'), [ref]$null, [ref]$null)
# EXPORT-VENUE-LEG-1 r20: Get-LegSpecRefusal plus every function of the script it calls, transitively (r19's bounded read: Read-SpecBytesWithin,
# Get-SpecReadBoundSec, Get-BytesSha256), so the probe runs the shipped function as the batch runs it and never a copy that lost a helper
$defs = @{}
foreach ($f in $ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $true)) { if (-not $defs.ContainsKey($f.Name)) { $defs[$f.Name] = $f } }
$todo = [System.Collections.Generic.Queue[string]]::new(); $todo.Enqueue('Get-LegSpecRefusal'); $load = [System.Collections.Generic.List[string]]::new()
while ($todo.Count) {
    $name = $todo.Dequeue()
    if ($load.Contains($name) -or -not $defs.ContainsKey($name)) { continue }
    $load.Add($name)
    foreach ($c in $defs[$name].Body.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] }, $true)) { $cn = $c.GetCommandName(); if ($cn) { $todo.Enqueue($cn) } }
}
if (-not $load.Contains('Get-LegSpecRefusal')) { throw 'Get-LegSpecRefusal is not defined in Invoke-VenueLeaseBatch.ps1' }
foreach ($name in $load) { . ([scriptblock]::Create($defs[$name].Extent.Text)) }
foreach ($p in @($args | Select-Object -Skip 1)) { $r = @(Get-LegSpecRefusal $p 'cpu'); Write-Output ("ROW|" + (Split-Path -Leaf $p) + "|" + $r[0] + "|" + $r[1]) }
"""


@requires_pwsh
class BatchPreflightParityTests(unittest.TestCase):
    """r6 (adversary A1, sol r5 key hardening): the lease batch's preflight (Get-LegSpecRefusal) refuses every leg spec Invoke-VenueLeg would refuse
    before its terminal try -- a root that is not one object, a control container that is not one object, a malformed look.pairedSeekFrames -- by
    calling the SAME module predicate, so such a leg is refused before a lease opens instead of failing (LEG_FAILED, no receipt) after it."""

    def test_the_preflight_refuses_what_the_leg_refuses_and_admits_the_committed_paired_leg(self) -> None:
        base = json.loads((DV / "legs" / "m16-1243-q1-cpu-look-paired-windowed-s2.json").read_text(encoding="utf-8"))
        look = dict(base["look"], contactSheetFrames=2)
        cases = {
            "ok": (base, ""),
            "ok-frames": (dict(base, look=dict(look, pairedSeekFrames=[50, 150])), ""),
            "arr-look": (dict(base, look=[base["look"]]), "look must be a single JSON object"),
            "arr-gen": (dict(base, generatorArgs=[base["generatorArgs"]]), "generatorArgs must be a single JSON object"),
            "dupe-frames": (dict(base, look=dict(look, pairedSeekFrames=[50, 50])), "pairedSeekFrames must not repeat a frame"),
            "count-frames": (dict(base, look=dict(look, pairedSeekFrames=[50])), "pairedSeekFrames names 1 frame(s)"),
            # r14: the generator's -ContactSheetSeekFrames contract, refused before a lease (the generator's own refusal is untyped to the leg)
            "order-frames": (dict(base, look=dict(look, pairedSeekFrames=[150, 50])), "pairedSeekFrames must be strictly ascending"),
            "range-frames": (dict(base, look=dict(look, pairedSeekFrames=[50, 1000000000])), "999999999"),
            "root-array": ([base], "is not a JSON object"),
        }
        tmp = tempfile.TemporaryDirectory(prefix="preflight-parity-")
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        paths = []
        for name, (doc, _) in cases.items():
            (root / f"{name}.json").write_text(json.dumps(doc), encoding="utf-8")
            paths.append(str(root / f"{name}.json"))
        script = root / "probe.ps1"
        script.write_text(PREFLIGHT_PROBE, encoding="utf-8")
        import subprocess
        from tools.repo_hygiene.test_playback_attr_3_cuda_behaviour import PWSH
        proc = subprocess.run([PWSH, "-NoProfile", "-File", str(script), str(DV)] + paths, capture_output=True, text=True, timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        rows = {line.split("|")[1][:-5]: line.split("|", 3)[2:] for line in proc.stdout.splitlines() if line.startswith("ROW|")}
        for name, (_, needle) in cases.items():
            with self.subTest(case=name):
                code, message = rows[name]
                if needle:
                    self.assertEqual(code, "LEG_SPEC_INVALID", message)
                    self.assertIn(needle, message)
                else:
                    self.assertEqual(code, "", message)


@requires_pwsh
class MissingLookPreflightTests(unittest.TestCase):
    """r7 (adversary r6 A2): a look leg with NO look property passed the shared shape predicate, so the batch preflight admitted it, opened its lease,
    and the leg then threw "Cannot index into a null array" reading look.pairedSeekFrames before any receipt. The predicate now refuses it, typed,
    so the preflight refuses it before a lease opens and the leg refuses it before anything is generated."""

    def test_the_shipped_paired_spec_minus_its_look_is_refused_by_the_preflight(self) -> None:
        base = json.loads(SHIPPED_LISTLESS_SPEC.read_text(encoding="utf-8"))
        cases = {"no-look": ({k: v for k, v in base.items() if k != "look"}, "look"), "with-look": (base, "")}
        tmp = tempfile.TemporaryDirectory(prefix="missing-look-")
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        paths = []
        for name, (doc, _) in cases.items():
            (root / f"{name}.json").write_text(json.dumps(doc), encoding="utf-8")
            paths.append(str(root / f"{name}.json"))
        (root / "probe.ps1").write_text(PREFLIGHT_PROBE, encoding="utf-8")
        import subprocess
        from tools.repo_hygiene.test_playback_attr_3_cuda_behaviour import PWSH
        proc = subprocess.run([PWSH, "-NoProfile", "-File", str(root / "probe.ps1"), str(DV)] + paths, capture_output=True, text=True, timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        rows = {line.split("|")[1][:-5]: line.split("|", 3)[2:] for line in proc.stdout.splitlines() if line.startswith("ROW|")}
        code, message = rows["no-look"]
        self.assertEqual(code, "LEG_SPEC_INVALID", message)
        self.assertIn("a look leg needs look", message)
        self.assertEqual(rows["with-look"][0], "", rows["with-look"][1])


@requires_windows_pwsh
class MissingLookLegTests(RunnerHarness, unittest.TestCase):
    def setUp(self) -> None:
        self.make_harness()
        self.gen.write_text(PAIRED_STUB_GENERATOR, encoding="utf-8")

    def test_a_look_leg_with_no_look_is_refused_typed_before_anything_runs(self) -> None:
        path = self.write_spec(leg_type="look", leg_id="no-look")
        spec = json.loads(path.read_text(encoding="utf-8"))
        del spec["look"]
        path.write_text(json.dumps(spec), encoding="utf-8")
        proc, receipt, submitted = self.run_leg("ultra-magnus", path, extra=["-Backend", "cpu"])
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        self.assertIn("DVE_LEG_SPEC_INVALID a look leg needs look", out)
        self.assertNotIn("Cannot index into a null array", out)
        self.assertIsNone(receipt, "a refused spec writes no receipt (like every other DVE_LEG_SPEC_INVALID)")
        self.assertEqual(submitted, [], "nothing is submitted")
        self.assertEqual(self.generator_calls(), [], "nothing is generated")


# r8: the collection-time block, rewritten AFTER the honest verdict: the claims a receipt could carry, so only the receipt writer's final validation can
# catch them. (The anchor is the last line of the collection block; the edit must apply exactly once, like every mutation here.)
VERDICT_DONE_ANCHOR = "        $pairedSeekInfo['frameMismatches'] = $seekVerdict.frameMismatches\n"
SIX_FRAMES = [50, 150, 250, 350, 450, 550]


def claimed_block(reported: list[int], requested: list[int] | None = None) -> str:
    frames = lambda xs: "@(" + ", ".join(str(x) for x in xs) + ")"
    text = (f"        $pairedSeekInfo['reportedFrames'] = {frames(reported)}; $pairedSeekInfo['framesHonoured'] = $true; "
            "$pairedSeekInfo['frameMismatches'] = @()\n")
    if requested is not None:
        text += f"        $pairedSeekInfo['requestedFrames'] = {frames(requested)}\n"
    return text


@requires_windows_pwsh
class PairedSeekCommittedStillSetTests(PairedStillsHarness, unittest.TestCase):
    """r8 (adversary r7 A2 / A1, Dot on #721 16:25:15Z, hub ACK): the paired stills a leg must hold are the COMMITTED spec's -- look.pairedSeekFrames when
    it lists them, otherwise look.contactSheetFrames stills frame-00 .. frame-<n-1> (the app's own numbering) -- never the stills that happened to be
    collected and never the frames a receipt claims. r7 checked only the stills it found: one valid paused still satisfied the shipped six-frame leg
    (A2), and a receipt whose requestedFrames named one frame narrowed final validation to frame-00 while five playing stills sat hash-listed beside it
    (A1). Every expected still must be present and paused, every hash-listed file must be one of them, a receipt frame list the committed spec does not
    carry is a typed mismatch, and a sidecar whose top level is not a JSON object (a one-element array) is no sidecar (adversary r7 A3)."""

    def shipped_spec(self, leg_id: str) -> Path:
        shipped = json.loads(SHIPPED_LISTLESS_SPEC.read_text(encoding="utf-8"))
        self.assertEqual((shipped["look"]["contactSheetFrames"], "pairedSeekFrames" in shipped["look"]), (6, False), "the shipped six-frame listless shape")
        path = self.write_spec(leg_type="look", leg_id=leg_id)
        spec = json.loads(path.read_text(encoding="utf-8"))
        spec["look"] = dict(shipped["look"], lookFlavor="classic")
        path.write_text(json.dumps(spec), encoding="utf-8")
        return path

    def run_case(self, spec: Path, sidecars: list[bytes], claim: str | None = None, extra_files: dict[str, bytes] | None = None,
                 partners: list[int] | None = None):
        runner ={"dv": self.mutated_runner([("Invoke-VenueLeg.ps1", VERDICT_DONE_ANCHOR, VERDICT_DONE_ANCHOR + claim)])} if claim else {}
        self.write_artifacts(sheet=True, raw_frames=True)
        self.write_seek_stills(sidecars)
        if partners is not None:
            write_in_pass_partners(self.artifacts, len(partners), frames=partners)
        seek = self.artifacts / "artifacts" / "paired-seek" / "contact-sheet" / "raw"
        for name, data in (extra_files or {}).items():
            (seek / name).write_bytes(data)
        proc, receipt, _ = self.run_leg("ultra-magnus", spec, extra=["-Backend", "cpu"], **runner)
        self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
        return receipt

    def assert_not_a_pass(self, receipt, *needles: str, final: bool = False) -> None:
        self.assertNotIn(receipt["outcome"], ("PASS", "ADVISORY"), receipt["outcomeDetail"])
        self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
        if final:
            self.assertIn("the receipt writer refuses it", receipt["outcomeDetail"])
        for needle in needles:
            self.assertIn(needle, receipt["outcomeDetail"])

    def test_a2_one_valid_still_of_the_shipped_six_is_not_a_pass_at_collection(self) -> None:
        receipt = self.run_case(self.shipped_spec("set-one-of-six"), [provenance_sidecar(50)])
        self.assert_not_a_pass(receipt, "PAIRED_SEEK_FRAMES_NOT_HONOURED", "frame-01", "frame-05")
        info = receipt["look"]["pairedSeek"]
        self.assertIs(info["framesHonoured"], False)
        self.assertEqual(len(info["reportedFrames"]), 6, "one entry per committed still, collected or not")

    def test_a2_one_valid_still_of_the_shipped_six_is_not_a_pass_at_final_validation(self) -> None:
        # the collection block claims what r7 derived from the one still it found (honoured, [50]); the writer re-derives six expected stills
        receipt = self.run_case(self.shipped_spec("setf-one-of-six"), [provenance_sidecar(50)], claim=claimed_block([50]))
        self.assert_not_a_pass(receipt, "PAIRED_SEEK", "frame-01", final=True)

    def test_a1_a_receipt_frame_list_cannot_narrow_final_validation(self) -> None:
        # adversary r7 A1's input: frame-00 paused at 50, frames 01-05 playing (in_pass); the receipt says requestedFrames [50] and every claim agrees
        playing = [provenance_sidecar(f, capture_mode="in_pass", playback_path=True) for f in SIX_FRAMES[1:]]
        receipt = self.run_case(self.shipped_spec("setf-narrowed"), [provenance_sidecar(50)] + playing, claim=claimed_block([50], requested=[50]))
        self.assert_not_a_pass(receipt, "requestedFrames", "frame-01", final=True)
        self.assertIn("capture_mode", receipt["outcomeDetail"], "the playing stills are provenance-checked, not skipped")

    def test_a1_every_hash_listed_file_is_one_of_the_committed_stills(self) -> None:
        # an extra playing still beside a complete set: a listed-frame leg (r7 never looked past frame-01) and the shipped listless leg
        extra = {"frame-0{n}.png": fixture_png("extra"), "frame-0{n}.json": provenance_sidecar(999, capture_mode="in_pass", playback_path=True)}
        for case, spec, sidecars in (("listed", lambda: self.paired_spec("set-extra-listed"), [provenance_sidecar(50), provenance_sidecar(150)]),
                                     ("listless", lambda: self.shipped_spec("set-extra-listless"), [provenance_sidecar(f) for f in SIX_FRAMES])):
            with self.subTest(case=case):
                self.fresh()
                n = len(sidecars)
                receipt = self.run_case(spec(), sidecars, extra_files={k.format(n=n): v for k, v in extra.items()})
                self.assert_not_a_pass(receipt, "PAIRED_SEEK_FRAMES_NOT_HONOURED", f"frame-0{n}")

    def test_a3_a_sidecar_that_is_a_one_element_array_is_not_a_pass(self) -> None:
        wrapped = b"[" + provenance_sidecar(50) + b"]"
        for case, spec, sidecars in (("listed", lambda: self.paired_spec("set-array-listed"), [wrapped, provenance_sidecar(150)]),
                                     ("listless", lambda: self.shipped_spec("set-array-listless"), [wrapped] + [provenance_sidecar(f) for f in SIX_FRAMES[1:]])):
            with self.subTest(case=case):
                self.fresh()
                receipt = self.run_case(spec(), sidecars)
                self.assert_not_a_pass(receipt, "PAIRED_SEEK_FRAMES_NOT_HONOURED", "frame-00")

    def test_r8_a1_a_collected_still_the_listing_leaves_out_is_not_invisible(self) -> None:
        # adversary r8 A1: six paused stills plus a playing frame-06 on disk; the listing (and every claim) leaves frame-06 out
        drop = "        $seekFiles = @($seekFiles | Where-Object { $_.name -notlike 'frame-06*' })\n"
        extra = {"frame-06.png": fixture_png("extra"), "frame-06.json": provenance_sidecar(999, capture_mode="in_pass", playback_path=True)}
        for final in (False, True):
            with self.subTest(final_validation=final):
                self.fresh()
                mutations = [("Invoke-VenueLeg.ps1", SEEK_INFO_ANCHOR, drop + SEEK_INFO_ANCHOR)]
                if final:
                    mutations.append(("Invoke-VenueLeg.ps1", VERDICT_DONE_ANCHOR, VERDICT_DONE_ANCHOR + claimed_block(SIX_FRAMES)))
                dv = self.mutated_runner(mutations)
                self.write_artifacts(sheet=True, raw_frames=True)
                self.write_seek_stills([provenance_sidecar(f) for f in SIX_FRAMES])
                seek = self.artifacts / "artifacts" / "paired-seek" / "contact-sheet" / "raw"
                for name, data in extra.items():
                    (seek / name).write_bytes(data)
                proc, receipt, _ = self.run_leg("ultra-magnus", self.shipped_spec("set-hidden" + ("-f" if final else "")), extra=["-Backend", "cpu"], dv=dv)
                self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
                self.assertEqual([f["name"] for f in receipt["look"]["pairedSeek"]["files"] if f["name"].startswith("frame-06")], [], "the listing left it out")
                self.assert_not_a_pass(receipt, "frame-06", final=final)

    def test_r8_a2_a_listless_still_of_another_frame_than_its_in_pass_partner_is_not_a_pass(self) -> None:
        # adversary r8 A2: in-pass frames [50, 150, ...]; valid paused stills at [51, 151, ...]
        shifted = [f + 1 for f in SIX_FRAMES]
        for claim in (None, claimed_block(shifted)):
            with self.subTest(final_validation=claim is not None):
                self.fresh()
                receipt = self.run_case(self.shipped_spec("set-shifted" + ("-f" if claim else "")), [provenance_sidecar(f) for f in shifted], claim=claim)
                self.assert_not_a_pass(receipt, "PAIRED_SEEK", "frame-00", "in-pass partner", final=claim is not None)

    def test_r8_fix2_a2_a_listed_still_keeps_its_in_pass_partner_but_not_the_partners_frame(self) -> None:
        # adversary r8 fix-1 A2 bound a listed still to its in-pass partner's display_frame, when the app could not steer a seek and replayed the in-pass
        # frames. r14: the runner now hands the list to the app (--contact-sheet-seek-frames), which seeks to it, so the partner shows the frame THIS
        # arm's measured pass grabbed (SAMEFRAME r1: H 249 for 250, C 44 for 50). Partners at 51 and 151 under a [50, 150] list are a PASS; the
        # pairing itself stays -- a partner that is not a playing in-pass grab with its image is still a mismatch (PairedSeekFramesForwardTests).
        for claim in (None, claimed_block([50, 150], requested=[50, 150])):
            with self.subTest(final_validation=claim is not None):
                self.fresh()
                receipt = self.run_case(self.paired_spec("set-listed-partner" + ("-f" if claim else "")), [provenance_sidecar(50), provenance_sidecar(150)], claim=claim,
                                        partners=[51, 151])
                self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
                self.assertIs(receipt["look"]["pairedSeek"]["framesHonoured"], True)

    def test_the_complete_six_still_paused_control_passes(self) -> None:
        for claim in (None, claimed_block(SIX_FRAMES)):
            with self.subTest(final_validation=claim is not None):
                self.fresh()
                receipt = self.run_case(self.shipped_spec("set-control" + ("-f" if claim else "")), [provenance_sidecar(f) for f in SIX_FRAMES], claim=claim)
                self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
                info = receipt["look"]["pairedSeek"]
                self.assertEqual(info["reportedFrames"], SIX_FRAMES)
                self.assertIs(info["framesHonoured"], True)
                self.assertNotIn("requestedFrames", info)


# r9 (adversary r8 cc8061a2 A1, Dot pr-721 21:52:55Z, hub ACK 6564543250): legType values that are not ONE string of the schema's enum. Every one of
# them, with look removed, passed the shared shape predicate on cc8061a2 (the array stringifies to 'look speed'), so the batch opened its lease and the
# leg then compared the array (truthy) and indexed the absent look before any receipt.
LEGTYPE_BAD = (("array", ["look", "speed"]), ("one-array", ["look"]), ("object", {"type": "look"}), ("number", 1), ("null", None), ("empty", ""),
               ("case", "LOOK"))


def run_preflight_probe(test: unittest.TestCase, cases: dict) -> dict:
    tmp = tempfile.TemporaryDirectory(prefix="legtype-shape-")
    test.addCleanup(tmp.cleanup)
    root = Path(tmp.name)
    paths = []
    for name, (doc, _) in cases.items():
        # r6 (adversary pass 6 A1): a str is the committed TEXT, written as is -- production reads the bytes (a duplicate member is refused there), json.dumps(doc) repairs it
        (root / f"{name}.json").write_text(doc if isinstance(doc, str) else json.dumps(doc), encoding="utf-8")
        paths.append(str(root / f"{name}.json"))
    (root / "probe.ps1").write_text(PREFLIGHT_PROBE, encoding="utf-8")
    import subprocess
    from tools.repo_hygiene.test_playback_attr_3_cuda_behaviour import PWSH
    proc = subprocess.run([PWSH, "-NoProfile", "-File", str(root / "probe.ps1"), str(DV)] + paths, capture_output=True, text=True, timeout=300)
    test.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
    return {line.split("|")[1][:-5]: line.split("|", 3)[2:] for line in proc.stdout.splitlines() if line.startswith("ROW|")}


@requires_pwsh
class LegTypeShapePreflightTests(unittest.TestCase):
    """r9 A1: legType must be ONE string of the schema's enum ("speed", "look"; case-sensitive, as the validator compares it). Anything else is a typed
    shape refusal in the shared predicate, so the lease batch's preflight refuses it before a lease opens. An ABSENT legType stays a speed leg, as the
    runner has always read it (the lease-batch fixtures rely on it); only a PRESENT value of the wrong shape is refused."""

    def test_r9_a1_a_legtype_that_is_not_one_enumerated_string_is_refused_by_the_preflight(self) -> None:
        base = json.loads(SHIPPED_LISTLESS_SPEC.read_text(encoding="utf-8"))
        no_look = {k: v for k, v in base.items() if k != "look"}
        cases = {f"bad-{name}": (dict(no_look, legType=value), "legType") for name, value in LEGTYPE_BAD}
        cases["bad-array-with-look"] = (dict(base, legType=["look", "speed"]), "legType")
        cases["ok-look"] = (base, "")
        cases["ok-absent"] = ({k: v for k, v in no_look.items() if k != "legType"}, "")
        rows = run_preflight_probe(self, cases)
        for name, (_, needle) in cases.items():
            with self.subTest(case=name):
                code, message = rows[name]
                if needle:
                    self.assertEqual(code, "LEG_SPEC_INVALID", message)
                    self.assertIn("legType must be one of", message)
                    self.assertNotIn("Cannot index", message)
                else:
                    self.assertEqual(code, "", message)


@requires_windows_pwsh
class LegTypeShapeLegTests(RunnerHarness, unittest.TestCase):
    def setUp(self) -> None:
        self.make_harness()
        self.gen.write_text(PAIRED_STUB_GENERATOR, encoding="utf-8")

    def test_r9_a1_a_legtype_array_is_refused_typed_at_leg_entry(self) -> None:
        for case, drop_look in (("array-no-look", True), ("array-with-look", False)):
            with self.subTest(case=case):
                path = self.write_spec(leg_type="look", leg_id=f"legtype-{case}")
                spec = json.loads(path.read_text(encoding="utf-8"))
                spec["legType"] = ["look", "speed"]
                if drop_look:
                    del spec["look"]
                path.write_text(json.dumps(spec), encoding="utf-8")
                self.gen_log.write_text("", encoding="utf-8")
                proc, receipt, submitted = self.run_leg("ultra-magnus", path, extra=["-Backend", "cpu"])
                out = proc.stdout + proc.stderr
                self.assertNotEqual(proc.returncode, 0, out)
                self.assertIn("DVE_LEG_SPEC_INVALID legType must be one of", out)
                self.assertNotIn("Cannot index into a null array", out)
                self.assertIsNone(receipt, "a refused spec writes no receipt (like every other DVE_LEG_SPEC_INVALID)")
                self.assertEqual(submitted, [], "nothing is submitted")
                self.assertEqual(self.generator_calls(), [], "nothing is generated")


@requires_pwsh
class ContactSheetCountShapePreflightTests(unittest.TestCase):
    """r9 fix 1 (adversary r9 a0936637 A2): a look leg's look.contactSheetFrames is a whole number from 1 to 60 (the schema's range and the generator's
    ValidateRange(1,60)); a JSON number with a fraction -- 1.4, and 6.0 too, which the paired verdict refuses as no whole number -- is refused. On a0936637
    the predicate returned null for 61 (with a 61-frame list), 0 (with []) and 1.4 (with [50]), so the batch opened a lease the generator then refused, or
    a 1.4 sheet was generated with one frame and refused only after collection."""

    def test_r9_fix1_a2_a_count_outside_1_to_60_or_not_whole_is_refused_by_the_preflight(self) -> None:
        base = json.loads(SHIPPED_LISTLESS_SPEC.read_text(encoding="utf-8"))
        look = base["look"]
        cases = {
            "c61-list": (dict(base, look=dict(look, contactSheetFrames=61, pairedSeekFrames=list(range(61)))), "contactSheetFrames"),
            "c61": (dict(base, look=dict(look, contactSheetFrames=61)), "contactSheetFrames"),
            "c0-empty": (dict(base, look=dict(look, contactSheetFrames=0, pairedSeekFrames=[])), "contactSheetFrames"),
            "c1.4": (dict(base, look=dict(look, contactSheetFrames=1.4, pairedSeekFrames=[50])), "contactSheetFrames"),
            "c6.0": (dict(base, look=dict(look, contactSheetFrames=6.0)), "contactSheetFrames"),
            "c-string": (dict(base, look=dict(look, contactSheetFrames="6")), "contactSheetFrames"),
            "c-absent": (dict(base, look={k: v for k, v in look.items() if k != "contactSheetFrames"}), "contactSheetFrames"),
            "ok-6": (base, ""),
            "ok-60": (dict(base, look=dict(look, contactSheetFrames=60)), ""),
            "ok-1-list": (dict(base, look=dict(look, contactSheetFrames=1, pairedSeekFrames=[50])), ""),
        }
        rows = run_preflight_probe(self, cases)
        for name, (_, needle) in cases.items():
            with self.subTest(case=name):
                code, message = rows[name]
                if needle:
                    self.assertEqual(code, "LEG_SPEC_INVALID", message)
                    self.assertIn("look.contactSheetFrames must be a whole number from 1 to 60", message)
                else:
                    self.assertEqual(code, "", message)


@requires_windows_pwsh
class PairedSeekRequirementParityTests(PairedStillsHarness, unittest.TestCase):
    """r9 fix 1 (adversary r9 a0936637 A1): the receipt writer requires a look.pairedSeek block exactly when the runner asks for paired stills -- a LOOK leg
    whose look.pairedSeek is Boolean true. On a0936637 it required one whenever look.pairedSeek -eq $true, which a speed leg carrying look.pairedSeek true
    and a look leg whose pairedSeek is the STRING "true" both satisfy; the runner asks neither for stills, so an otherwise good run ended INVALID
    (RECEIPT_FIELD_ABSENT). Each case must end exactly as its control (the same spec without pairedSeek)."""

    def outcome(self, spec: dict, leg_id: str):
        self.fresh()
        self.write_artifacts(sheet=True, raw_frames=True)
        path = self.tmp / f"parity-{leg_id}.json"
        path.write_text(json.dumps(dict(spec, legId=leg_id)), encoding="utf-8")
        proc, receipt, _ = self.run_leg("ultra-magnus", path, extra=["-Backend", "cpu"])
        self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
        return receipt

    def test_r9_fix1_a1_a_spec_the_runner_asks_no_paired_stills_of_needs_no_paired_block(self) -> None:
        look_spec = json.loads(self.write_spec(leg_type="look", leg_id="parity-base").read_text(encoding="utf-8"))
        speed_spec = json.loads(self.write_spec(leg_type="speed", leg_id="parity-base-speed").read_text(encoding="utf-8"))
        speed_spec.update(visualCapture=False, visualCaptureOptOutReason="paired-block parity fixture")
        for case, spec, control in (
                ("look-string-true", dict(look_spec, look=dict(look_spec["look"], pairedSeek="true")), look_spec),
                ("speed-bool-true", dict(speed_spec, look={"contactSheetFrames": 2, "lookFlavor": "classic", "pairedSeek": True}),
                 dict(speed_spec, look={"contactSheetFrames": 2, "lookFlavor": "classic"}))):
            with self.subTest(case=case):
                expected = self.outcome(control, f"{case}-control")
                receipt = self.outcome(spec, case)
                self.assertNotIn("RECEIPT_FIELD_ABSENT", receipt["outcomeDetail"])
                self.assertEqual(receipt["outcome"], expected["outcome"], receipt["outcomeDetail"])
                self.assertIsNone(receipt["look"]["pairedSeek"] if isinstance(receipt.get("look"), dict) else None)


IN_PASS_RAW = ("artifacts", "contact-sheet", "raw")


@requires_windows_pwsh
class PairedSeekInPassPartnerTests(PairedStillsHarness, unittest.TestCase):
    """r9 (adversary r8 cc8061a2 A2 / A3, Dot pr-721 21:52:55Z, hub ACK 6564543250): a paired still is the paused rendition of a frame the measured pass
    PRESENTED, so its in-pass partner must be one: contact-sheet\\raw\\frame-<ii>.json saying capture_mode "in_pass" and playback_path Boolean true, as
    the app writes an in-pass grab (MainWindow.cpp in-pass sidecar writer), AND contact-sheet\\raw\\frame-<ii>.png hash-listed beside it. cc8061a2 read
    only the partner's display_frame: six paused stills against six paused (seek/false) partners stayed honoured (A2), and six partner sidecars with only
    frame-00.png stayed honoured (A3). Both are typed mismatches now, at collection and at the receipt writer's final validation. The complete control is
    PairedSeekCommittedStillSetTests.test_the_complete_six_still_paused_control_passes (unchanged)."""

    def run_partner_case(self, leg_id: str, partner_fields: dict | None = None, partner_of: tuple[int, ...] = tuple(range(6)),
                         drop_pngs: tuple[int, ...] = (), final: bool = False):
        runner = {"dv": self.mutated_runner([("Invoke-VenueLeg.ps1", VERDICT_DONE_ANCHOR, VERDICT_DONE_ANCHOR + claimed_block(SIX_FRAMES))])} if final else {}
        self.write_artifacts(sheet=True, raw_frames=True)
        self.write_seek_stills([provenance_sidecar(f) for f in SIX_FRAMES])
        raw = self.artifacts.joinpath(*IN_PASS_RAW)
        for i in partner_of if partner_fields else ():
            side = {"capture_mode": "in_pass", "playback_path": True, "display_frame": SIX_FRAMES[i]}
            for key, value in partner_fields.items():
                if value is KeyError:
                    side.pop(key)
                else:
                    side[key] = value
            (raw / f"frame-{i:02d}.json").write_bytes(json.dumps(side).encode("utf-8"))
        for i in drop_pngs:
            (raw / f"frame-{i:02d}.png").unlink()
        spec = PairedSeekCommittedStillSetTests.shipped_spec(self, leg_id + ("-f" if final else ""))
        proc, receipt, _ = self.run_leg("ultra-magnus", spec, extra=["-Backend", "cpu"], **runner)
        self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
        return receipt

    def assert_invalid(self, receipt, *needles: str, final: bool = False) -> None:
        PairedSeekCommittedStillSetTests.assert_not_a_pass(self, receipt, "PAIRED_SEEK_FRAMES_NOT_HONOURED", *needles, final=final)
        if not final:
            self.assertIs(receipt["look"]["pairedSeek"]["framesHonoured"], False)

    def test_r9_a2_a_partner_that_was_not_an_in_pass_playing_grab_is_not_a_pass(self) -> None:
        for case, fields in (("seek-false", {"capture_mode": "seek", "playback_path": False}), ("no-mode", {"capture_mode": KeyError}),
                             ("no-path", {"playback_path": KeyError}), ("string-true", {"playback_path": "true"}), ("int-one", {"playback_path": 1}),
                             ("case-mode", {"capture_mode": "In_Pass"})):
            for final in ((False, True) if case in ("seek-false", "string-true") else (False,)):
                with self.subTest(case=case, final_validation=final):
                    self.fresh()
                    receipt = self.run_partner_case(f"partner-{case}", partner_fields=fields, final=final)
                    self.assert_invalid(receipt, "frame-00", "in-pass partner", final=final)

    def test_r9_a3_every_partner_needs_its_own_hash_listed_png(self) -> None:
        for final in (False, True):
            with self.subTest(final_validation=final):
                self.fresh()
                receipt = self.run_partner_case("partner-pngs", drop_pngs=(1, 2, 3, 4, 5), final=final)
                self.assert_invalid(receipt, "frame-01", "frame-05", "contact-sheet\\raw\\frame-01.png", final=final)

    def test_r9_fix2_a1_a_negative_display_frame_identifies_no_presented_frame(self) -> None:
        # adversary r9 7240a133 A1: frame-00's paused still AND its in-pass partner both say display_frame -1; every hash and provenance is valid
        stills = [-1] + SIX_FRAMES[1:]
        for final in (False, True):
            with self.subTest(final_validation=final):
                self.fresh()
                runner = {"dv": self.mutated_runner([("Invoke-VenueLeg.ps1", VERDICT_DONE_ANCHOR, VERDICT_DONE_ANCHOR + claimed_block(stills))])} if final else {}
                self.write_artifacts(sheet=True, raw_frames=True)
                self.write_seek_stills([provenance_sidecar(f) for f in stills])
                (self.artifacts.joinpath(*IN_PASS_RAW) / "frame-00.json").write_bytes(
                    json.dumps({"capture_mode": "in_pass", "playback_path": True, "display_frame": -1}).encode("utf-8"))
                spec = PairedSeekCommittedStillSetTests.shipped_spec(self, "partner-negative" + ("-f" if final else ""))
                proc, receipt, _ = self.run_leg("ultra-magnus", spec, extra=["-Backend", "cpu"], **runner)
                self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
                self.assert_invalid(receipt, "frame-00", "non-negative", final=final)

    def test_r9_combined_a_missing_partner_png_and_a_seek_partner_in_one_receipt_is_not_a_pass(self) -> None:
        for final in (False, True):
            with self.subTest(final_validation=final):
                self.fresh()
                receipt = self.run_partner_case("partner-combined", partner_fields={"capture_mode": "seek", "playback_path": False}, partner_of=(2,),
                                                drop_pngs=(1,), final=final)
                self.assert_invalid(receipt, "frame-01", "frame-02", final=final)
                if not final:
                    blamed = sorted({m[:8] for m in receipt["look"]["pairedSeek"]["frameMismatches"]})
                    self.assertEqual(blamed, ["frame-01", "frame-02"], "each defect is named, the intact stills are not blamed")


# r10 (sol r9 key B1, r9 adversary successor ADV-A1, fable r9 hardening): files that hash-match their listing but are no PNG image. On ac26ee87 every one
# of them, as a paused still OR as its in-pass partner, was honoured (framesHonoured=true, PASS) at collection and at final validation alike.
_GOOD = fixture_png("good", width=4, height=3)


def png_of(width: int, height: int, depth: int, colour: int, interlace: int, idat: bytes, extra: bytes = b"") -> bytes:
    """A PNG whose IDAT payload is given verbatim (already zlib-compressed, or deliberately not)."""
    return (b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, depth, colour, 0, 0, interlace)) + extra
            + png_chunk(b"IDAT", idat) + png_chunk(b"IEND", b""))


def adam7_raw(width: int, height: int, bytes_per_pixel: int) -> bytes:
    """The filter-0 scanlines of an Adam7-interlaced image (every non-empty pass, in pass order)."""
    out = b""
    for xs, ys, dx, dy in ((0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4), (0, 2, 2, 4), (1, 0, 2, 2), (0, 1, 1, 2)):
        pw, ph = max(0, -(-(width - xs) // dx)), max(0, -(-(height - ys) // dy))
        if pw and ph:
            out += (b"\x00" + bytes((i * 13) & 0xFF for i in range(pw * bytes_per_pixel))) * ph
    return out


_RGB_ROWS = b"".join(b"\x00" + bytes(12) for _ in range(3))   # the 4x3 RGB scanlines _GOOD holds
_BAD_ADLER = bytearray(zlib.compress(_RGB_ROWS))
_BAD_ADLER[-1] ^= 0xFF
# r10 fix 1 (adversary r10 77fc99fa A1): a container that is well-formed but whose IDAT holds no (or not enough, or no valid) image data. 77fc99fa walked
# the chunks only, so the adversary's 65-byte 1x1 RGB PNG whose IDAT inflates to 0 bytes (Pillow: "image file is truncated") was accepted.
ADVERSARY_R10_A1 = bytes.fromhex("89504e470d0a1a0a0000000d4948445200000001000000010802000000907753de0000000849444154789c030000000001480689d20000000049454e44ae426082")
NOT_A_PNG = (("zero-byte", b""),                                                     # sha256 e3b0c442...b855, sol r9's repro
             ("four-byte-non-png", b"GIF8"),
             ("idat-inflates-to-nothing", ADVERSARY_R10_A1),                          # adversary r10 77fc99fa A1, verbatim
             ("truncated-no-iend", _GOOD[:-12]),                                     # cut before IEND
             ("truncated-mid-chunk", _GOOD[:len(_GOOD) - 20]),                       # cut inside IDAT
             ("wrong-signature", b"\x89PNX" + _GOOD[4:]),
             ("zero-width-ihdr", fixture_png("w0", width=0, height=3)),
             ("zero-height-ihdr", fixture_png("h0", width=4, height=0)),
             ("renamed-jpeg", b"\xff\xd8\xff\xe0\x00\x10JFIF\x00\x01\x01" + bytes(96)),
             ("no-idat", _GOOD[:8] + _GOOD[8:33] + png_chunk(b"IEND", b"")),
             ("idat-short-two-of-three-rows", png_of(4, 3, 8, 2, 0, zlib.compress(_RGB_ROWS[:26]))),
             ("idat-one-byte-over", png_of(4, 3, 8, 2, 0, zlib.compress(_RGB_ROWS + b"\x00"))),
             ("idat-filter-type-9", png_of(4, 3, 8, 2, 0, zlib.compress(b"\x09" + _RGB_ROWS[1:]))),
             ("idat-not-zlib", png_of(4, 3, 8, 2, 0, bytes(range(40)))),
             ("idat-bad-adler32", png_of(4, 3, 8, 2, 0, bytes(_BAD_ADLER))),
             ("ihdr-bad-crc", _GOOD[:29] + bytes(b ^ 0xFF for b in _GOOD[29:33]) + _GOOD[33:]),
             ("palette-without-plte", png_of(1, 1, 8, 3, 0, zlib.compress(b"\x00\x00"))),
             ("interlaced-with-flat-scanlines", png_of(5, 5, 8, 2, 1, zlib.compress(b"".join(b"\x00" + bytes(15) for _ in range(5))))))
# r11 fix 1 (adversary r11 b4a4147f): A1 a second IHDR that contradicts the first (the 1x1 header was checked, Pillow reads it as truncated); A2 an IDAT
# zlib stream with no Adler-32 trailer (Python zlib: incomplete); A3 (advisory) a 2^31-1 square 16-bit RGBA IHDR that threw an Int64 overflow instead of
# being refused. All three verbatim. Siblings of the same class -- chunk sequences a PNG decoder refuses: an unknown critical chunk, a second PLTE, a PLTE
# after the image data, IDAT chunks that are not consecutive, a zlib trailer that is present but not where the deflate data ends, and a deflate stream
# that never ends (no final block). The unit check reads them all; collection and final validation call the same helper (Get-DvPairedSeekVerdict).
ADVERSARY_R11_A1 = bytes.fromhex("89504e470d0a1a0a0000000d4948445200000001000000010802000000907753de0000000d4948445200000002000000020802000000fdd49a730000000c49444154789c63606060000000040001f61738550000000049454e44ae426082")
ADVERSARY_R11_A2 = bytes.fromhex("89504e470d0a1a0a0000000d4948445200000001000000010802000000907753de0000000849444154789c636060600000dd36fd700000000049454e44ae426082")
ADVERSARY_R11_A3 = bytes.fromhex("89504e470d0a1a0a0000000d494844527fffffff7fffffff10060000004459d7250000000c49444154789c63606060000000040001f61738550000000049454e44ae426082")
_RGB_STREAM = zlib.compress(_RGB_ROWS)
_RAW_DEFLATE = zlib.compressobj(6, zlib.DEFLATED, -15)
_RGB_DEFLATE = _RAW_DEFLATE.compress(_RGB_ROWS) + _RAW_DEFLATE.flush()
_RAW_NOFINAL = zlib.compressobj(6, zlib.DEFLATED, -15)
_RGB_NOFINAL = _RAW_NOFINAL.compress(_RGB_ROWS) + _RAW_NOFINAL.flush(zlib.Z_SYNC_FLUSH)   # every row, but no final block: the stream never ends
_ADLER = struct.pack(">I", zlib.adler32(_RGB_ROWS) & 0xFFFFFFFF)
_IHDR_4X3 = png_chunk(b"IHDR", struct.pack(">IIBBBBB", 4, 3, 8, 2, 0, 0, 0))
R11_NOT_A_PNG = (("second-ihdr-contradicts-first", ADVERSARY_R11_A1),
                 ("idat-zlib-without-adler32", ADVERSARY_R11_A2),
                 ("ihdr-2gib-square-rgba16", ADVERSARY_R11_A3),
                 ("unknown-critical-chunk", png_of(4, 3, 8, 2, 0, _RGB_STREAM, extra=png_chunk(b"ABCD", b"x"))),
                 ("second-plte", png_of(1, 1, 8, 3, 0, zlib.compress(b"\x00\x00"), extra=png_chunk(b"PLTE", b"\x10\x20\x30") * 2)),
                 ("plte-after-idat", b"\x89PNG\r\n\x1a\n" + _IHDR_4X3 + png_chunk(b"IDAT", _RGB_STREAM) + png_chunk(b"PLTE", b"\x10\x20\x30") + png_chunk(b"IEND", b"")),
                 ("idat-not-consecutive", b"\x89PNG\r\n\x1a\n" + _IHDR_4X3 + png_chunk(b"IDAT", _RGB_STREAM[:6]) + png_chunk(b"tEXt", b"k\x00v")
                  + png_chunk(b"IDAT", _RGB_STREAM[6:]) + png_chunk(b"IEND", b"")),
                 ("idat-junk-before-adler32", png_of(4, 3, 8, 2, 0, b"\x78\x9c" + _RGB_DEFLATE + b"\x00\x00\x00\x00" + _ADLER)),
                 ("idat-deflate-never-ends", png_of(4, 3, 8, 2, 0, b"\x78\x9c" + _RGB_NOFINAL + _ADLER)))
# r11 fix 2 (adversary r11 5a79915c A1): an ancillary chunk whose size, place or count the image fixes, broken (Pillow refuses each). Verbatim: a 1-byte
# tRNS on an RGB image. Siblings the pass named (grey tRNS of 1 byte, empty gAMA, empty sRGB, empty pHYs) and more of the class (gAMA after PLTE, pHYs
# after IDAT, tRNS on an RGBA image, a repeated gAMA, a PLTE in a greyscale image, a palette tRNS longer than the palette).
ADVERSARY_R11_FIX2_A1 = bytes.fromhex("89504e470d0a1a0a0000000d4948445200000001000000010802000000907753de0000000174524e530040e6d8660000000c49444154789c63606060000000040001f61738550000000049454e44ae426082")
_GREY_1X1 = zlib.compress(b"\x00\x80")
R11_FIX2_NOT_A_PNG = (("rgb-trns-one-byte", ADVERSARY_R11_FIX2_A1),
                      ("grey-trns-one-byte", png_of(1, 1, 8, 0, 0, _GREY_1X1, extra=png_chunk(b"tRNS", b"\x00"))),
                      ("empty-gama", png_of(4, 3, 8, 2, 0, _RGB_STREAM, extra=png_chunk(b"gAMA", b""))),
                      ("empty-srgb", png_of(4, 3, 8, 2, 0, _RGB_STREAM, extra=png_chunk(b"sRGB", b""))),
                      ("empty-phys", png_of(4, 3, 8, 2, 0, _RGB_STREAM, extra=png_chunk(b"pHYs", b""))),
                      ("gama-after-plte", png_of(1, 1, 8, 3, 0, zlib.compress(b"\x00\x00"), extra=png_chunk(b"PLTE", b"\x10\x20\x30") + png_chunk(b"gAMA", struct.pack(">I", 45455)))),
                      ("phys-after-idat", b"\x89PNG\r\n\x1a\n" + _IHDR_4X3 + png_chunk(b"IDAT", _RGB_STREAM) + png_chunk(b"pHYs", bytes(9)) + png_chunk(b"IEND", b"")),
                      ("rgba-trns", png_of(1, 1, 8, 6, 0, zlib.compress(bytes(5)), extra=png_chunk(b"tRNS", bytes(6)))),
                      ("gama-repeated", png_of(4, 3, 8, 2, 0, _RGB_STREAM, extra=png_chunk(b"gAMA", struct.pack(">I", 45455)) * 2)),
                      ("grey-with-plte", png_of(1, 1, 8, 0, 0, _GREY_1X1, extra=png_chunk(b"PLTE", b"\x10\x20\x30"))),
                      ("palette-trns-longer-than-palette", png_of(1, 1, 8, 3, 0, zlib.compress(b"\x00\x00"), extra=png_chunk(b"PLTE", b"\x10\x20\x30") + png_chunk(b"tRNS", b"\x00\x00"))))
# controls the r11 check must still accept: stored (level 0) deflate blocks, and the fixed-size chunks a Qt-written PNG carries (gAMA, sRGB, pHYs).
# (r13: r11's "ok-ancillary-chunk" control, a tEXt chunk, is now REFUSED -- the hub's r13 ruling puts no text chunk on the allowlist, because the leg
# writes none; it moved to R13_NOT_A_PNG as "text-chunk-tEXt". r13 fix 1: so are r11's "ok-rgb-trns" and "ok-palette-trns" -- tRNS and PLTE are off the
# allowlist too; they moved to R13_FIX1_NOT_A_PNG.)
R11_PNG_CONTROLS = (("ok-stored-blocks.png", png_of(4, 3, 8, 2, 0, zlib.compress(_RGB_ROWS, 0))),
                    ("ok-gama-srgb-phys.png", png_of(4, 3, 8, 2, 0, _RGB_STREAM, extra=png_chunk(b"sRGB", b"\x00") + png_chunk(b"gAMA", struct.pack(">I", 45455))
                                                     + png_chunk(b"pHYs", struct.pack(">IIB", 3780, 3780, 1)))))
# r12 (adversary r12 e68b3f74): A1 an IDAT chunk whose CRC-32 is wrong (one bit of the verbatim input's CRC flipped; Pillow: bad IDAT checksum) was
# accepted, because only non-IDAT chunks had their CRC checked. Verbatim, plus the class: a bad CRC on the middle one of three split IDAT chunks, and on
# the last one. A2 (advisory) an IEND chunk with data, its CRC correct. A3 (advisory, a control): hIST is valid after a suggested palette (PLTE) in an
# RGB image; the check refused it as having no palette.
ADVERSARY_R12_A1 = bytes.fromhex("89504E470D0A1A0A0000000D4948445200000001000000010802000000907753DE0000000C49444154789C63606060000000040001F71738550000000049454E44AE426082")
_SPLIT_IDAT = (png_chunk(b"IDAT", _RGB_STREAM[:5]), png_chunk(b"IDAT", _RGB_STREAM[5:9]), png_chunk(b"IDAT", _RGB_STREAM[9:]))


def _bad_crc(chunk: bytes) -> bytes:
    return chunk[:-4] + bytes(b ^ 0x01 for b in chunk[-4:])


R12_NOT_A_PNG = (("idat-bad-crc", ADVERSARY_R12_A1),
                 ("split-idat-middle-bad-crc", b"\x89PNG\r\n\x1a\n" + _IHDR_4X3 + _SPLIT_IDAT[0] + _bad_crc(_SPLIT_IDAT[1]) + _SPLIT_IDAT[2] + png_chunk(b"IEND", b"")),
                 ("split-idat-last-bad-crc", b"\x89PNG\r\n\x1a\n" + _IHDR_4X3 + _SPLIT_IDAT[0] + _SPLIT_IDAT[1] + _bad_crc(_SPLIT_IDAT[2]) + png_chunk(b"IEND", b"")),
                 ("iend-with-data", b"\x89PNG\r\n\x1a\n" + _IHDR_4X3 + png_chunk(b"IDAT", _RGB_STREAM) + png_chunk(b"IEND", b"\x00")))


def _rows_whose_adler_ends_in_ff(width: int, height: int) -> bytes:
    """r12 fix 2: filter-0 RGB scanlines of a width x height image whose zlib Adler-32 ends in 0xFF (searched over the first pixel, deterministic).
    (Only the LAST trailer byte can be borrowed this way: Adler-32's low 16 bits are a sum mod 65521, never 0xFFFF, so two 0xFF bytes never end it.)"""
    rest = bytes(3 * width - 3)
    for v in range(1 << 24):
        rows = b"".join(b"\x00" + (v.to_bytes(3, "big") if y == 0 else b"\x00\x00\x00") + rest for y in range(height))
        if zlib.adler32(rows) & 0xFF == 0xFF:
            return rows
    raise AssertionError("no such scanline")


# r12 fix 2 (adversary r12 0f6daf3a A1): a zlib stream whose Adler-32 trailer is cut short was accepted when the cut byte was 0xFF, because the
# inflater's synthetic 0xFF tail supplied it. Verbatim, plus the class: the last 0xFF byte cut from a searched 1x1 and a searched 4x3 RGB stream.
ADVERSARY_R12_FIX2_A1 = bytes.fromhex("89504e470d0a1a0a0000000d4948445200000001000000010802000000907753de0000000b49444154789c63f8c7c0000002fe002bd6f0e10000000049454e44ae426082")
R12_FIX2_NOT_A_PNG = (("adler32-last-byte-ff-cut", ADVERSARY_R12_FIX2_A1),
                      ("adler32-ff-cut-1x1", png_of(1, 1, 8, 2, 0, zlib.compress(_rows_whose_adler_ends_in_ff(1, 1))[:-1])),
                      ("adler32-ff-cut-4x3", png_of(4, 3, 8, 2, 0, zlib.compress(_rows_whose_adler_ends_in_ff(4, 3))[:-1])))
R12_PNG_CONTROLS = (("ok-adler32-ends-in-ff-4x3.png", png_of(4, 3, 8, 2, 0, zlib.compress(_rows_whose_adler_ends_in_ff(4, 3)))),
                    ("ok-adler32-verbatim-uncut.png", png_of(1, 1, 8, 2, 0, bytes.fromhex("789c63f8c7c0000002fe00ff"))),
                    ("ok-split-idat-r12.png", b"\x89PNG\r\n\x1a\n" + _IHDR_4X3 + b"".join(_SPLIT_IDAT) + png_chunk(b"IEND", b"")))
# (r13: r12's "ok-rgb-plte-hist" control is now REFUSED -- hIST is not on the allowlist; it moved to R13_NOT_A_PNG as "hist-after-suggested-plte".)
# r13 (sol r12 key B1, r12 adversary successor ADV-A1): a PNG with valid CRCs and image data but a chunk the check did not know was SKIPPED, so a
# malformed ancillary payload passed and a hash-matching pair of them was honoured. Verbatim: sol's zTXt with compression method 1 and the r12 adversary's
# empty iCCP (Pillow 12.2.0 refuses both). The check now fails CLOSED on a fixed allowlist (IHDR, PLTE, IDAT, IEND, sRGB, gAMA, pHYs, tRNS: the survey
# in the r13 run dir's png-chunk-survey.txt). The class: every other chunk type, WELL-formed or not (text, compressed, colour-profile, private, other
# ancillaries PNG defines), and an allowlisted chunk whose enumerated or ranged field PNG does not define (sRGB intent 4, gAMA 0, pHYs unit 2,
# pHYs pixels-per-unit over 2^31-1).
SOL_R12_B1_ZTXT = bytes.fromhex("89504e470d0a1a0a0000000d4948445200000001000000010802000000907753de000000047a5458746b000178c845eb4d0000000c49444154789c63606060000000040001f61738550000000049454e44ae426082")
ADVERSARY_R12_EMPTY_ICCP = bytes.fromhex("89504e470d0a1a0a0000000d4948445200000001000000010802000000907753de0000000069434350a589193e0000000c49444154789c63606060000000040001f61738550000000049454e44ae426082")
_RGB_1X1 = zlib.compress(bytes(4))


def _rgb_with(*chunks: bytes) -> bytes:
    return png_of(4, 3, 8, 2, 0, _RGB_STREAM, extra=b"".join(chunks))


R13_NOT_A_PNG = (("sol-r12-b1-ztxt-method-1", SOL_R12_B1_ZTXT),
                 ("adversary-r12-empty-iccp", ADVERSARY_R12_EMPTY_ICCP),
                 ("text-chunk-tEXt", _rgb_with(png_chunk(b"tEXt", b"k\x00v"))),
                 ("well-formed-ztxt", _rgb_with(png_chunk(b"zTXt", b"k\x00\x00" + zlib.compress(b"v")))),
                 ("well-formed-itxt", _rgb_with(png_chunk(b"iTXt", b"k\x00\x00\x00\x00\x00v"))),
                 ("well-formed-iccp", _rgb_with(png_chunk(b"iCCP", b"p\x00\x00" + zlib.compress(bytes(128))))),
                 ("hist-after-suggested-plte", png_of(1, 1, 8, 2, 0, _RGB_1X1, extra=png_chunk(b"PLTE", b"\x00\x00\x00") + png_chunk(b"hIST", b"\x00\x01"))),
                 ("chrm", _rgb_with(png_chunk(b"cHRM", bytes(32)))),
                 ("time", _rgb_with(png_chunk(b"tIME", bytes.fromhex("07ea0b02150000")))),
                 ("bkgd", _rgb_with(png_chunk(b"bKGD", bytes(6)))),
                 ("sbit", _rgb_with(png_chunk(b"sBIT", b"\x08\x08\x08"))),
                 ("private-ancillary", _rgb_with(png_chunk(b"prVt", b"x"))),
                 ("exif", _rgb_with(png_chunk(b"eXIf", b"MM\x00\x2a\x00\x00\x00\x08"))),
                 ("srgb-intent-4", _rgb_with(png_chunk(b"sRGB", b"\x04"))),
                 ("gama-zero", _rgb_with(png_chunk(b"gAMA", bytes(4)))),
                 ("gama-over-2-31", _rgb_with(png_chunk(b"gAMA", b"\x80\x00\x00\x00"))),
                 ("phys-unit-2", _rgb_with(png_chunk(b"pHYs", struct.pack(">IIB", 3780, 3780, 2)))),
                 ("phys-ppu-over-2-31", _rgb_with(png_chunk(b"pHYs", struct.pack(">IIB", 0x80000000, 3780, 1)))),
                 ("srgb-repeated", _rgb_with(png_chunk(b"sRGB", b"\x00"), png_chunk(b"sRGB", b"\x00"))))
# r13 fix 1 (adversary r13 ebd1da64): A1 a 1x1 palette image whose one pixel indexes entry 255 of a one-entry PLTE (the check never decoded palette
# indices); A2 an RGB image whose tRNS comes BEFORE its suggested PLTE (the order check applied to palette images only). Both verbatim. The leg writes
# no PLTE and no tRNS (survey), so the fix takes both off the allowlist and refuses a palette image at its IHDR. The class: every PLTE / tRNS shape the
# r11-r13 controls accepted (an RGB tRNS, a palette tRNS, a suggested palette, a plain palette image).
ADVERSARY_R13_A1 = bytes.fromhex("89504e470d0a1a0a0000000d494844520000000100000001080300000028cb34bb00000003504c544510203008018aa40000000a49444154789c63f80f0001010100b138f6140000000049454e44ae426082")
ADVERSARY_R13_A2 = bytes.fromhex("89504e470d0a1a0a0000000d4948445200000001000000010802000000907753de0000000674524e530000000000006ea6079100000003504c5445000000a77a3dda0000000c49444154789c63606060000000040001f61738550000000049454e44ae426082")
R13_FIX1_NOT_A_PNG = (("adversary-r13-a1-palette-index-past-plte", ADVERSARY_R13_A1),
                      ("adversary-r13-a2-trns-before-suggested-plte", ADVERSARY_R13_A2),
                      ("rgb-trns", _rgb_with(png_chunk(b"tRNS", bytes(6)))),
                      ("palette-trns", png_of(1, 1, 8, 3, 0, zlib.compress(b"\x00\x00"), extra=png_chunk(b"PLTE", b"\x10\x20\x30") + png_chunk(b"tRNS", b"\x80"))),
                      ("suggested-plte", png_of(1, 1, 8, 2, 0, _RGB_1X1, extra=png_chunk(b"PLTE", b"\x00\x00\x00"))),
                      ("palette", png_of(1, 1, 8, 3, 0, zlib.compress(b"\x00\x00"), extra=png_chunk(b"PLTE", b"\x10\x20\x30"))),
                      ("grey-trns", png_of(1, 1, 8, 0, 0, _GREY_1X1, extra=png_chunk(b"tRNS", b"\x00\x80"))))
_ALLOWLIST = "not on the PNG chunk allowlist (IHDR, IDAT, IEND, sRGB, gAMA, pHYs)"
R13_TYPED = {"bad-r13-sol-r12-b1-ztxt-method-1.png": f"its zTXt chunk at byte 33 is {_ALLOWLIST}",
             "bad-r13-adversary-r12-empty-iccp.png": f"its iCCP chunk at byte 33 is {_ALLOWLIST}",
             "bad-r13-text-chunk-tEXt.png": f"its tEXt chunk at byte 33 is {_ALLOWLIST}",
             "bad-r13-private-ancillary.png": f"its prVt chunk at byte 33 is {_ALLOWLIST}",
             "bad-r13-hist-after-suggested-plte.png": f"its PLTE chunk at byte 33 is {_ALLOWLIST}: the leg writes no palette",
             "bad-r13f1-adversary-r13-a1-palette-index-past-plte.png": f"its IHDR colour type 3 is a palette image, which needs a PLTE chunk, and PLTE is {_ALLOWLIST}",
             "bad-r13f1-adversary-r13-a2-trns-before-suggested-plte.png": f"its tRNS chunk at byte 33 is {_ALLOWLIST}",
             "bad-r13f1-suggested-plte.png": f"its PLTE chunk at byte 33 is {_ALLOWLIST}: the leg writes no palette",
             "bad-r13f1-grey-trns.png": f"its tRNS chunk at byte 33 is {_ALLOWLIST}",
             "bad-r11-unknown-critical-chunk.png": f"its ABCD chunk at byte 33 is {_ALLOWLIST}: a critical chunk PNG does not define",
             "bad-r13-srgb-intent-4.png": "its sRGB chunk at byte 33 has rendering intent 4",
             "bad-r13-gama-zero.png": "its gAMA chunk at byte 33 has gamma 0",
             "bad-r13-phys-unit-2.png": "its pHYs chunk at byte 33 has unit specifier 2",
             "bad-r13-phys-ppu-over-2-31.png": "its pHYs chunk at byte 33 has pixels per unit 2147483648 x 3780",
             "bad-r13-srgb-repeated.png": "its sRGB chunk at byte 46 repeats"}
# r13 controls: the leg's own chunk sequences, byte for byte from the survey (a Qt grab: IHDR pHYs IDAT IEND; a strip: IHDR sRGB gAMA pHYs IDAT IEND;
# a bare IHDR IDAT IEND), and every field value PNG defines at its edge.
_SURVEY_PHYS = png_chunk(b"pHYs", bytes.fromhex("00000ec400000ec401"))
R13_PNG_CONTROLS = (("ok-r13-survey-grab.png", _rgb_with(_SURVEY_PHYS)),
                    ("ok-r13-survey-strip.png", _rgb_with(png_chunk(b"sRGB", b"\x00"), png_chunk(b"gAMA", bytes.fromhex("0000b18f")),
                                                          png_chunk(b"pHYs", bytes.fromhex("00000ec300000ec301")))),
                    ("ok-r13-survey-rgba-grab.png", png_of(1, 1, 8, 6, 0, zlib.compress(bytes(5)), extra=_SURVEY_PHYS)),
                    ("ok-r13-srgb-intent-3.png", _rgb_with(png_chunk(b"sRGB", b"\x03"))),
                    ("ok-r13-gama-max.png", _rgb_with(png_chunk(b"gAMA", b"\x7f\xff\xff\xff"))),
                    ("ok-r13-phys-unit-0-max.png", _rgb_with(png_chunk(b"pHYs", struct.pack(">IIB", 0x7FFFFFFF, 0, 0)))),
                    ("ok-r13-grey-phys.png", png_of(1, 1, 8, 0, 0, _GREY_1X1, extra=_SURVEY_PHYS)))
PNG_PROBE = r"""
$ErrorActionPreference = 'Stop'
Import-Module (Join-Path $args[0] 'DualVenueRunner.psm1') -Force
foreach ($p in @($args | Select-Object -Skip 1)) { $r = Get-DvPngImageProblem ([IO.File]::ReadAllBytes($p)); Write-Output ("ROW|" + (Split-Path -Leaf $p) + "|" + $(if ($null -eq $r) { 'OK' } else { $r })) }
"""


@requires_pwsh
class PngImageCheckUnitTests(unittest.TestCase):
    """r10: Get-DvPngImageProblem, the one image check both members of every pair go through. Each NOT_A_PNG shape is refused with a reason; well-formed
    PNGs (the fixtures, a 1x1 grey, a 16-bit RGBA, an interlaced one) are accepted. (RED on ac26ee87: the function did not exist.)"""

    def test_r10_b1_a_file_that_is_not_a_png_is_refused_and_a_png_is_accepted(self) -> None:
        tmp = tempfile.TemporaryDirectory(prefix="png-shape-")
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        grey = b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 0, 0, 0, 0)) + png_chunk(b"IDAT", zlib.compress(b"\x00\x80")) + png_chunk(b"IEND", b"")
        rgba16 = b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 16, 6, 0, 0, 0)) + png_chunk(b"IDAT", zlib.compress(bytes(9))) + png_chunk(b"IEND", b"")
        laced = b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 1)) + png_chunk(b"IDAT", zlib.compress(bytes(4))) + png_chunk(b"IEND", b"")
        bad_depth = b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 4, 2, 0, 0, 0)) + png_chunk(b"IDAT", zlib.compress(bytes(4))) + png_chunk(b"IEND", b"")
        # well-formed controls the stricter r10 fix 1 check must still accept: a properly Adam7-interlaced image, a palette image with its PLTE, a 1-bit
        # grey image (sub-byte rows), IDAT split across three chunks, and a 1920x1080 RGB frame the size the app grabs (and fast enough at that size)
        laced5 = png_of(5, 5, 8, 2, 1, zlib.compress(adam7_raw(5, 5, 3)))
        palette = png_of(1, 1, 8, 3, 0, zlib.compress(b"\x00\x00"), extra=png_chunk(b"PLTE", b"\x10\x20\x30"))
        onebit = png_of(9, 2, 1, 0, 0, zlib.compress(b"\x00\xff\x80" * 2))
        stream = zlib.compress(_RGB_ROWS)
        split = (b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 4, 3, 8, 2, 0, 0, 0)) + png_chunk(b"IDAT", stream[:5])
                 + png_chunk(b"IDAT", stream[5:9]) + png_chunk(b"IDAT", stream[9:]) + png_chunk(b"IEND", b""))
        hd_rows = b"".join(b"\x01" + bytes((x * 7 + y) & 0xFF for x in range(1920 * 3)) for y in range(1080))
        hd = png_of(1920, 1080, 8, 2, 0, zlib.compress(hd_rows, 6))
        cases = {**{f"bad-{n}.png": (b, False) for n, b in NOT_A_PNG}, "bad-depth.png": (bad_depth, False),
                 "ok-fixture.png": (_GOOD, True), "ok-grey.png": (grey, True), "ok-rgba16.png": (rgba16, True), "ok-interlaced.png": (laced, True),
                 "ok-interlaced-5x5.png": (laced5, True), "ok-1bit.png": (onebit, True), "ok-split-idat.png": (split, True),
                 "bad-r13f1-palette-with-plte.png": (palette, False),   # (r13 fix 1: was "ok-palette"; PLTE is off the allowlist)
                 "ok-1920x1080.png": (hd, True),
                 **{f"bad-r11-{n}.png": (b, False) for n, b in R11_NOT_A_PNG}, **{f"bad-r11f2-{n}.png": (b, False) for n, b in R11_FIX2_NOT_A_PNG},
                 **{n: (b, True) for n, b in R11_PNG_CONTROLS},
                 **{f"bad-r12-{n}.png": (b, False) for n, b in R12_NOT_A_PNG}, **{f"bad-r12f2-{n}.png": (b, False) for n, b in R12_FIX2_NOT_A_PNG},
                 **{n: (b, True) for n, b in R12_PNG_CONTROLS},
                 **{f"bad-r13-{n}.png": (b, False) for n, b in R13_NOT_A_PNG}, **{n: (b, True) for n, b in R13_PNG_CONTROLS},
                 **{f"bad-r13f1-{n}.png": (b, False) for n, b in R13_FIX1_NOT_A_PNG}}
        for name, (data, _) in cases.items():
            (root / name).write_bytes(data)
        (root / "probe.ps1").write_text(PNG_PROBE, encoding="utf-8")
        import subprocess
        from tools.repo_hygiene.test_playback_attr_3_cuda_behaviour import PWSH
        proc = subprocess.run([PWSH, "-NoProfile", "-File", str(root / "probe.ps1"), str(DV)] + [str(root / n) for n in cases], capture_output=True, text=True, timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        rows = {line.split("|")[1]: line.split("|", 2)[2] for line in proc.stdout.splitlines() if line.startswith("ROW|")}
        for name, (_, ok) in cases.items():
            with self.subTest(case=name):
                self.assertIn(name, rows, proc.stdout + proc.stderr)
                if ok:
                    self.assertEqual(rows[name], "OK")
                else:
                    self.assertNotEqual(rows[name], "OK", f"{name} is no PNG image")
                if name in R13_TYPED:
                    self.assertIn(R13_TYPED[name], rows[name], "r13: the refusal is TYPED -- it names the chunk and why")


    def test_r13_fix2_a_zlib_stream_the_check_cannot_place_or_a_header_over_1_gib_is_refused(self) -> None:
        """r13 fix 2 (adversary r13 8db7736e): A1 a zlib header with CINFO 8 (a 64 KiB window RFC 1950 forbids) and A3 four junk bytes between the deflate
        data and the Adler-32 both passed on a runtime with no ZLibStream (Windows PowerShell 5.1), whose raw-deflate fallback checked neither. Verbatim,
        run under powershell.exe: now refused (the fallback is gone; no ZLibStream = cannot verify = refused). Under pwsh the CINFO check is explicit.
        A2 a 2 x 2^29 1-bit interlaced header passed the one-pass 1 GiB estimate but implies 1.5 GiB (Adam7); it is now refused at the cap, typed,
        before any inflation (on 8db7736e the reason was a truncation found AFTER inflating)."""
        tmp = tempfile.TemporaryDirectory(prefix="png-r13f2-")
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        a1 = bytes.fromhex("89504e470d0a1a0a0000000d49484452000000010000000108000000003a7e9b550000000a49444154881c636800000082008101d4fe600000000049454e44ae426082")
        a3 = bytes.fromhex("89504e470d0a1a0a0000000d49484452000000010000000108000000003a7e9b550000000e49444154789c636800000000000000820081151c21590000000049454e44ae426082")
        a2 = png_of(2, 1 << 29, 1, 0, 1, zlib.compress(b"\x00" * 64))
        for name, data in (("a1.png", a1), ("a3.png", a3), ("a2.png", a2), ("ok-control.png", _GOOD)):
            (root / name).write_bytes(data)
        (root / "probe.ps1").write_text(PNG_PROBE, encoding="utf-8")
        import shutil
        import subprocess
        from tools.repo_hygiene.test_playback_attr_3_cuda_behaviour import PWSH

        def probe(exe: str, names: list[str]) -> dict[str, str]:
            proc = subprocess.run([exe, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(root / "probe.ps1"), str(DV)] + [str(root / n) for n in names],
                                  capture_output=True, text=True, timeout=300)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            return {line.split("|")[1]: line.split("|", 2)[2] for line in proc.stdout.splitlines() if line.startswith("ROW|")}

        rows = probe(PWSH, ["a1.png", "a3.png", "a2.png", "ok-control.png"])
        with self.subTest(runtime="pwsh", case="a1-cinfo-8"):
            self.assertIn("does not start with a zlib header", rows["a1.png"])
        with self.subTest(runtime="pwsh", case="a3-junk-before-adler32"):
            self.assertNotEqual(rows["a3.png"], "OK")
        with self.subTest(runtime="pwsh", case="a2-adam7-over-1-gib"):
            self.assertIn("interlaced, 1610612736 bytes of image data, larger than any still this check reads (1 GiB)", rows["a2.png"])
        with self.subTest(runtime="pwsh", case="control"):
            self.assertEqual(rows["ok-control.png"], "OK")
        ps51 = shutil.which("powershell.exe") or shutil.which("powershell")
        if ps51 is None:
            return   # (no Windows PowerShell 5.1 on this host, e.g. hosted ubuntu: the pwsh half above still ran; not a skip)
        rows51 = probe(ps51, ["a1.png", "a3.png", "ok-control.png"])
        for name in ("a1.png", "a3.png", "ok-control.png"):
            with self.subTest(runtime="powershell-5.1", case=name):
                self.assertIn("cannot be verified here: this runtime has no System.IO.Compression.ZLibStream", rows51[name])


SEEK_RAW = ("artifacts", "paired-seek", "contact-sheet", "raw")


@requires_windows_pwsh
class PairedSeekImageContentTests(PairedStillsHarness, unittest.TestCase):
    """r10 (sol r9 key B1, r9 adversary successor ADV-A1 DualVenueRunner.psm1:2048): a paired comparison is two IMAGES of one frame. A paused still, or
    its in-pass partner, whose file hash-matches its listing but is no decodable PNG (zero bytes, four bytes, truncated, wrong signature, a zero-size IHDR,
    a JPEG renamed .png) is a typed mismatch naming the frame, framesHonoured=false and INVALID -- on a listed and a listless leg, at collection and at the
    receipt writer's final validation. The complete pair of valid images is the control."""

    def run_image_case(self, leg_id: str, member: str | None, data: bytes = b"", listed: bool = False, final: bool = False):
        frames = [50, 150] if listed else SIX_FRAMES
        if final:
            leg_id += "-f"
        runner = {"dv": self.mutated_runner([("Invoke-VenueLeg.ps1", VERDICT_DONE_ANCHOR,
                                              VERDICT_DONE_ANCHOR + claimed_block(frames, requested=frames if listed else None))])} if final else {}
        self.write_artifacts(sheet=True, raw_frames=True)
        self.write_seek_stills([provenance_sidecar(f) for f in frames])
        if member is not None:
            folder = SEEK_RAW if member == "paused" else IN_PASS_RAW
            self.artifacts.joinpath(*folder, "frame-00.png").write_bytes(data)
        spec = self.paired_spec(leg_id, frames) if listed else PairedSeekCommittedStillSetTests.shipped_spec(self, leg_id)
        proc, receipt, _ = self.run_leg("ultra-magnus", spec, extra=["-Backend", "cpu"], **runner)
        self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
        return receipt

    def assert_image_mismatch(self, receipt, member: str, final: bool) -> None:
        where = "frame-00.png is not a decodable PNG" if member == "paused" else "in-pass partner image contact-sheet\\raw\\frame-00.png is not a decodable PNG"
        PairedSeekCommittedStillSetTests.assert_not_a_pass(self, receipt, "PAIRED_SEEK_FRAMES_NOT_HONOURED", where, final=final)
        if not final:
            info = receipt["look"]["pairedSeek"]
            self.assertIs(info["framesHonoured"], False)
            self.assertEqual(sorted({m[:8] for m in info["frameMismatches"]}), ["frame-00"], "only the frame with the bad image is blamed")

    def test_r10_b1_a_zero_byte_or_four_byte_image_in_either_member_is_not_a_pass(self) -> None:
        # (the third shape is adversary r10 77fc99fa A1's verbatim input: a well-formed container whose IDAT inflates to 0 bytes)
        for shape, data in NOT_A_PNG[:3]:
            for member in ("paused", "partner"):
                for listed in (True, False):
                    for final in (False, True):
                        with self.subTest(shape=shape, member=member, listed=listed, final_validation=final):
                            self.fresh()
                            receipt = self.run_image_case(f"img-{shape[:4]}-{member[:4]}-{'l' if listed else 'n'}", member, data, listed=listed, final=final)
                            self.assert_image_mismatch(receipt, member, final)

    def test_r10_b1_every_other_non_png_shape_in_either_member_is_not_a_pass(self) -> None:
        for shape, data in NOT_A_PNG[3:]:
            for member in ("paused", "partner"):
                with self.subTest(shape=shape, member=member):
                    self.fresh()
                    receipt = self.run_image_case(f"img-{shape}-{member[:4]}", member, data)
                    self.assert_image_mismatch(receipt, member, final=False)

    def test_r13_b1_a_malformed_ancillary_chunk_in_either_member_is_not_a_pass(self) -> None:
        # r13 (sol r12 key B1): sol's probe -- hash-matching stills, frame 50 first, seek/false paused provenance, in_pass/true partner provenance --
        # with sol's zTXt (compression method 1) or the r12 adversary's empty iCCP as either member. On d78a0bf9 the reader returned framesHonoured=true
        # with no mismatch; now each is a typed mismatch naming frame-00, INVALID, on a listed and a listless leg and at final validation.
        for shape, data in (("ztxt", SOL_R12_B1_ZTXT), ("iccp", ADVERSARY_R12_EMPTY_ICCP)):
            for member in ("paused", "partner"):
                for listed, final in ((True, False), (False, False), (True, True)):
                    with self.subTest(shape=shape, member=member, listed=listed, final_validation=final):
                        self.fresh()
                        receipt = self.run_image_case(f"r13-{shape}-{member[:4]}-{'l' if listed else 'n'}", member, data, listed=listed, final=final)
                        self.assert_image_mismatch(receipt, member, final)
                        if not final:
                            self.assertIn(f"{'zTXt' if shape == 'ztxt' else 'iCCP'} chunk at byte 33 is not on the PNG chunk allowlist",
                                          " ".join(receipt["look"]["pairedSeek"]["frameMismatches"]))

    def test_r13_fix1_a_palette_or_trns_image_in_either_member_is_not_a_pass(self) -> None:
        # r13 fix 1 (adversary r13 ebd1da64 A1 / A2): each verbatim input as either member of the same paired probe. On ebd1da64 the image check
        # returned null for both (honoured); now each is a typed frame-00 mismatch, INVALID, listed, listless and at final validation.
        for shape, data, why in (("a1", ADVERSARY_R13_A1, "IHDR colour type 3 is a palette image"), ("a2", ADVERSARY_R13_A2, "tRNS chunk at byte 33 is not on the PNG chunk allowlist")):
            for member in ("paused", "partner"):
                for listed, final in ((True, False), (False, False), (True, True)):
                    with self.subTest(shape=shape, member=member, listed=listed, final_validation=final):
                        self.fresh()
                        receipt = self.run_image_case(f"r13f1-{shape}-{member[:4]}-{'l' if listed else 'n'}", member, data, listed=listed, final=final)
                        self.assert_image_mismatch(receipt, member, final)
                        if not final:
                            self.assertIn(why, " ".join(receipt["look"]["pairedSeek"]["frameMismatches"]))

    def test_r10_the_valid_image_pair_control_passes(self) -> None:
        for listed in (True, False):
            for final in (False, True):
                with self.subTest(listed=listed, final_validation=final):
                    self.fresh()
                    receipt = self.run_image_case(f"img-control-{'l' if listed else 'n'}", None, listed=listed, final=final)
                    self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
                    self.assertIs(receipt["look"]["pairedSeek"]["framesHonoured"], True)


# r14 (SAMEFRAME r1 INCONCLUSIVE, sol r13 B3): the generator's own seek-list parameter, as playback-attr-3-cuda-job.ps1 declares it, so the stub records
# the list the runner binds (a plain-param stub would put an undeclared splatted key in $args, where the call log never shows it).
SEEK_LIST_STUB_GENERATOR = STUB_GENERATOR.replace(PARAMS_ANCHOR, "$AutomationSettingsDir,$GpuPreLaunches,[switch]$ContactSheetPairedSeek,[int[]]$ContactSheetSeekFrames)")
# SAMEFRAME r1 leg 2 (C = d36cba60, fullscreen s2): the in-pass display_frames a slower arm's measured pass grabbed -- never the requested list.
C_ARM_IN_PASS = [44, 139, 231, 321, 405, 488]
SAMEFRAME_SPECS = {scale: DV / "legs" / f"m16-1243-q1-cpu-look-sameframe-fullscreen-s{scale}.json" for scale in (2, 4)}


def bound_generator_args(call: str) -> dict[str, str]:
    return dict(part.split("=", 1) for part in call.split(";") if "=" in part)


@requires_windows_pwsh
class PairedSeekFramesForwardTests(PairedStillsHarness, unittest.TestCase):
    """r14 (SAMEFRAME r1 INCONCLUSIVE, sol r13 B3): a committed look.pairedSeekFrames reaches the app. Invoke-VenueLeg read the list and checked the
    stills against it, but bound only ContactSheet, ContactSheetFrames and ContactSheetPairedSeek, so each arm paused on its OWN in-pass frames
    (r1: H 50,150,249,..., C 44,139,231,...) and no H/C pair shared a frame. The list is now bound as the generator's -ContactSheetSeekFrames (the
    app's --contact-sheet-seek-frames, #735). Because the app then seeks to the LIST, each paused still is bound to its requested frame and its in-pass
    partner keeps its provenance and image checks, but no longer has to show the same frame: the partner is the frame THIS arm's measured pass grabbed."""

    def setUp(self) -> None:
        self.make_harness()
        self.gen.write_text(SEEK_LIST_STUB_GENERATOR, encoding="utf-8")

    def fresh(self) -> None:
        self.doCleanups()
        self.setUp()

    def six_frame_spec(self, leg_id: str, frames: list[int] | None = SIX_FRAMES) -> Path:
        path = self.write_spec(leg_type="look", leg_id=leg_id)
        spec = json.loads(path.read_text(encoding="utf-8"))
        spec["look"] = {"contactSheetFrames": 6, "lookFlavor": "classic", "pairedSeek": True}
        if frames is not None:
            spec["look"]["pairedSeekFrames"] = list(frames)
        path.write_text(json.dumps(spec), encoding="utf-8")
        return path

    def run_six(self, spec: Path, stills: list[bytes], partners: list[int], final: bool = False):
        runner = {"dv": self.mutated_runner([("Invoke-VenueLeg.ps1", VERDICT_DONE_ANCHOR, VERDICT_DONE_ANCHOR + claimed_block(SIX_FRAMES, requested=SIX_FRAMES))])} if final else {}
        self.write_artifacts(sheet=True, raw_frames=True)
        self.write_seek_stills(stills)
        write_in_pass_partners(self.artifacts, len(partners), frames=partners)
        proc, receipt, _ = self.run_leg("ultra-magnus", spec, extra=["-Backend", "cpu"], **runner)
        self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
        return receipt

    def test_r14_the_listed_frames_are_bound_as_the_generators_contact_sheet_seek_frames(self) -> None:
        self.run_six(self.six_frame_spec("fwd-listed"), [provenance_sidecar(f) for f in SIX_FRAMES], SIX_FRAMES)
        bound = bound_generator_args(self.generator_calls()[-1])
        self.assertEqual(bound.get("ContactSheetPairedSeek"), "True")
        self.assertEqual(bound.get("ContactSheetFrames"), "6")
        self.assertEqual(bound.get("ContactSheetSeekFrames"), "50 150 250 350 450 550", "the committed look.pairedSeekFrames, in order, as the app's seek list")

    def test_r14_a_listless_paired_leg_binds_no_seek_list(self) -> None:
        self.run_six(self.six_frame_spec("fwd-listless", frames=None), [provenance_sidecar(f) for f in SIX_FRAMES], SIX_FRAMES)
        bound = bound_generator_args(self.generator_calls()[-1])
        self.assertEqual(bound.get("ContactSheetPairedSeek"), "True")
        self.assertNotIn("ContactSheetSeekFrames", bound, "a listless leg's job is the text it was: the app replays its in-pass frames")

    def test_r14_a_listed_leg_whose_in_pass_partners_show_other_frames_passes(self) -> None:
        # the C arm of SAMEFRAME r1: the app seeks to the list, the measured pass grabbed 44, 139, ... -- a same-frame cross-arm still set, not a mismatch
        for final in (False, True):
            with self.subTest(final_validation=final):
                self.fresh()
                receipt = self.run_six(self.six_frame_spec("fwd-c-arm" + ("-f" if final else "")), [provenance_sidecar(f) for f in SIX_FRAMES], C_ARM_IN_PASS, final=final)
                self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
                info = receipt["look"]["pairedSeek"]
                self.assertEqual(info["requestedFrames"], SIX_FRAMES)
                self.assertEqual(info["reportedFrames"], SIX_FRAMES)
                self.assertIs(info["framesHonoured"], True)

    def test_r14_a_listed_still_at_another_frame_than_requested_is_still_not_a_pass(self) -> None:
        stills = [provenance_sidecar(f) for f in SIX_FRAMES[:5]] + [provenance_sidecar(549)]
        receipt = self.run_six(self.six_frame_spec("fwd-off"), stills, C_ARM_IN_PASS)
        PairedSeekCommittedStillSetTests.assert_not_a_pass(self, receipt, "PAIRED_SEEK_FRAMES_NOT_HONOURED", "frame-05 reported display_frame 549, requested 550")

    def test_r14_a_listed_leg_still_needs_a_playing_in_pass_partner_with_an_image(self) -> None:
        for case in ("paused-partner", "no-partner-png"):
            for final in (False, True):
                with self.subTest(case=case, final_validation=final):
                    self.fresh()
                    spec = self.six_frame_spec(f"fwd-{case}" + ("-f" if final else ""))
                    runner = {"dv": self.mutated_runner([("Invoke-VenueLeg.ps1", VERDICT_DONE_ANCHOR, VERDICT_DONE_ANCHOR + claimed_block(SIX_FRAMES, requested=SIX_FRAMES))])} if final else {}
                    self.write_artifacts(sheet=True, raw_frames=True)
                    self.write_seek_stills([provenance_sidecar(f) for f in SIX_FRAMES])
                    write_in_pass_partners(self.artifacts, 6, frames=C_ARM_IN_PASS)
                    raw = self.artifacts.joinpath(*IN_PASS_RAW)
                    if case == "paused-partner":
                        (raw / "frame-02.json").write_bytes(provenance_sidecar(C_ARM_IN_PASS[2]))
                    else:
                        (raw / "frame-02.png").unlink()
                    proc, receipt, _ = self.run_leg("ultra-magnus", spec, extra=["-Backend", "cpu"], **runner)
                    self.assertIsNotNone(receipt, proc.stdout + proc.stderr)
                    PairedSeekCommittedStillSetTests.assert_not_a_pass(self, receipt, "PAIRED_SEEK", "frame-02", "in-pass partner", final=final)

    def test_r14_a_list_the_generator_would_refuse_is_refused_before_anything_runs(self) -> None:
        # the generator's -ContactSheetSeekFrames contract: strictly ascending, each 0..999999999 (CONTACT_SHEET_SEEK_FRAMES_INVALID otherwise, an
        # untyped throw to the leg, after the batch has opened its lease). Distinct-but-unordered and out-of-range lists are shape refusals now.
        for frames, leg_id, needle in (([150, 50, 250, 350, 450, 550], "bad-order", "strictly ascending"),
                                       ([50, 150, 250, 350, 450, 1000000000], "bad-range", "999999999"),
                                       ([50, 150, 250, 350, 450, 3000000000], "bad-int32", "999999999")):
            with self.subTest(case=leg_id):
                proc, receipt, submitted = self.run_leg("ultra-magnus", self.six_frame_spec(leg_id, frames), extra=["-Backend", "cpu"])
                out = proc.stdout + proc.stderr
                self.assertNotEqual(proc.returncode, 0, out)
                self.assertIn("DVE_LEG_SPEC_INVALID look.pairedSeekFrames", out)
                self.assertIn(needle, out)
                self.assertIsNone(receipt)
                self.assertEqual(submitted, [], "nothing is submitted")
                self.assertEqual(self.generator_calls(), [], "nothing is generated")


@requires_pwsh
class SameFrameLegSpecTests(unittest.TestCase):
    """r14: the two committed same-frame specs SAMEFRAME r2 runs (production refuses an uncommitted spec, LEG_SPEC_NOT_COMMITTED). Each is its paired
    fullscreen spec plus look.pairedSeekFrames at 50, 150, ..., 550: one frame per contact-sheet still, strictly ascending, inside the measured pass of
    M16-1243 at 25 s (SAMEFRAME r1 H: timeline_delta 599, presented 596-599; the clip has 937 frames), and the lease batch's preflight admits both."""

    def test_r14_each_sameframe_spec_is_its_paired_fullscreen_spec_plus_the_frame_list(self) -> None:
        for scale, path in SAMEFRAME_SPECS.items():
            with self.subTest(scale=scale):
                spec = json.loads(path.read_text(encoding="utf-8"))
                paired = json.loads((DV / "legs" / f"m16-1243-q1-cpu-look-paired-fullscreen-s{scale}.json").read_text(encoding="utf-8"))
                self.assertEqual(spec["legId"], path.stem)
                self.assertEqual(spec["scaleFactor"], scale, "r6 (adversary A2): the scale in the name is the scale asked for")
                expected = dict(paired, legId=path.stem, look=dict(paired["look"], pairedSeekFrames=SIX_FRAMES))
                self.assertEqual(spec, expected, "legId and look.pairedSeekFrames are the only differences")
                self.assertIsNone(typed_json_diff(spec, expected), "r6: and no value changed JSON type (true is not 1)")
                frames = spec["look"]["pairedSeekFrames"]
                self.assertEqual(len(frames), spec["look"]["contactSheetFrames"])
                self.assertEqual(frames, sorted(set(frames)), "strictly ascending")
                self.assertLess(max(frames), int(spec["playSeconds"] * 23.976), "inside the measured pass at the clip's native rate")

    def test_r14_the_lease_batch_preflight_admits_both_sameframe_specs(self) -> None:
        cases = {path.stem: (path.read_text(encoding="utf-8"), "") for path in SAMEFRAME_SPECS.values()}   # r6 (pass 6 A1): the committed text, as production reads it
        rows = run_preflight_probe(self, cases)
        for name in cases:
            with self.subTest(spec=name):
                self.assertEqual(rows[name][0], "", rows[name][1])


# LOOK-ASSIST-GRADE-REFERENCE-CORPUS-1: the per-clip played window N (requiredSourceFrames = ceil(playSeconds x native fps), the venue receipts' oracle) and the
# clip's native rate; the seek list is round(N * (k + 0.5) / 6), k = 0..5 (M16-1243 uses the newest receipt's conformLastFrame + 1 = 596). The two 59.94 fps
# clips name playbackConform 'off' (test_every_leg_on_the_59_94_fps_clips_names_its_conform_arm: an unnamed arm silently conforms to 24 fps).
# r1 (adversary A1/A2): M16-1456 is 969 frames (16.17 s at 59.94 fps), so its leg plays 16 s (N = ceil(16 x 59.94) = 960) and every seek frame is under 969.
GRADE_CORPUS_WINDOWS = {"M16-1457": (1499, 59.94), "M16-1456": (960, 59.94), "M16-1243": (596, 23.976)}


def typed_json_diff(actual: object, expected: object, path: str = "$") -> str | None:
    """r6 (sol r5 B1): the first difference between two JSON documents, comparing the JSON TYPE as well as the value, or None when they are identical.
    Python's == says True == 1 == 1.0, so assertEqual(spec, expected) admitted a numeric 1 or 1.0 where the spec says true; the runner's evaluator
    (Test-DvCriteria) reads a Boolean criterion type-strictly, so a spec that differs only in that type is a different measurement. Key order is not compared."""
    if type(actual) is not type(expected):
        return f"{path}: {actual!r} ({type(actual).__name__}) is not {expected!r} ({type(expected).__name__})"
    if isinstance(expected, dict):
        if set(actual) != set(expected):
            return f"{path}: keys {sorted(actual)} differ from {sorted(expected)}"
        return next((d for k in expected if (d := typed_json_diff(actual[k], expected[k], f"{path}.{k}"))), None)
    if isinstance(expected, list):
        if len(actual) != len(expected):
            return f"{path}: {len(actual)} items differ from {len(expected)}"
        return next((d for i, (a, e) in enumerate(zip(actual, expected)) if (d := typed_json_diff(a, e, f"{path}[{i}]"))), None)
    if isinstance(expected, float):   # adversary A6: -0.0 == 0.0 in Python, but they are two JSON texts
        return None if repr(actual) == repr(expected) else f"{path}: {actual!r} != {expected!r}"
    return None if actual == expected else f"{path}: {actual!r} != {expected!r}"


def loads_refusing_duplicates(text: str) -> object:
    """r6 (adversary pass 6 A1): json.loads keeps the LAST of two members with one name, so a spec holding "playSeconds":17,"playSeconds":16 reads as 16 and a
    test built on it (or on json.dumps of it) probes repaired bytes. Production refuses the text (Find-VenueJsonDuplicateMember in the lease batch's preflight)
    and PowerShell's ConvertFrom-Json refuses names that differ only by case, so both spellings raise here."""
    def pairs(items: list) -> dict:
        names = [k for k, _ in items]
        folded = [k.casefold() for k in names]
        if len(set(folded)) != len(folded):
            raise ValueError(f"duplicate member name in {sorted(names)}")
        return dict(items)
    return json.loads(text, object_pairs_hook=pairs)


# r7 (adversary pass 8 A2): the JSON type of every criterion metric the tracked legs gate on, as a LITERAL. The evaluator reads a Boolean criterion type-strictly and
# a numeric one coercively (numeric telemetry 1 satisfies value 1, never true), so the type is part of the measurement; a metric carried by a single spec has no
# neighbour to be compared with, so the census needs a pin. A metric not listed here is still held to one type and one spelling across the legs.
METRIC_VALUE_TYPES = {
    **{m: "bool" for m in ("benchAffinityApplied", "corePartitionTopologyOk", "dualIsoClassAgrees", "lookAssistForced", "partitionLoadApplied", "renderPipeTimed")},
    **{m: "str" for m in ("appAffinityObserved", "lookFlavorReported", "windowToggleEvidenceReason")},
    **{m: "float" for m in ("conformSourceFps", "selfHealL1FpsRatio", "selfHealL2FpsRatio", "selfHealL3FpsRatio")},
    **{m: "int" for m in (
        "conformAudioSyncRequests", "conformMaxJump", "conformRepeats", "conformTailUnpaintedFrames", "cpuFrames", "cpuReducedReconFrames", "exportFramesFailed", "framesExported",
        "gpuFramesTotal", "profileFramesSucceeded", "rows", "stageFramesSeen", "selfHealPreLaunches", "selfHealSettingsStoreDeleted", "selfHealL4FlagCleared",
        "windowTogglesAdvanced", "windowTogglesDriven", "windowTogglesKeptPlaying", "windowTogglesRequested",
        *(f"selfHealL{n}{field}" for n in (1, 2) for field in ("BreakerTrip", "CpuFrames", "CudaFrames", "GpuPreviewFrames", "InjectedFaultCode", "PreLaunchOk",
                                                                  "RefusedGpuPlaybackRecon", "SafeStartFlag")),
        *(f"selfHealL3{field}" for field in ("CpuFrames", "CudaFrames", "GpuPreviewFrames", "InjectedFaultCode", "PreLaunchOk", "RefusedGpuPlaybackRecon", "SafeStartFlag",
                                             "SafeStartRoute")))},
}


def criterion_census_problems(specs: dict) -> list:
    """r7 (adversary pass 7 A1): one criterion VALUE TYPE and one SPELLING per runtime metric, over every spec given (name -> parsed spec)."""
    seen: dict = {}
    spellings: dict = {}
    pinned_wrong: list = []
    for name, spec in specs.items():
        for role, per_backend in (spec.get("criteria") or {}).items():
            for backend, criteria in per_backend.items():
                for criterion in criteria:
                    pinned_name = next((m for m in METRIC_VALUE_TYPES if m.casefold() == criterion["metric"].casefold()), None)
                    pinned = METRIC_VALUE_TYPES.get(pinned_name)
                    if pinned_name is not None and pinned_name != criterion["metric"]:
                        pinned_wrong.append(f"{name}:{role}.{backend} {criterion['metric']!r} is a respelling of the pinned {pinned_name!r}")
                    if pinned is not None and type(criterion["value"]).__name__ != pinned:
                        pinned_wrong.append(f"{name}:{role}.{backend} {criterion['metric']}={criterion['value']!r} is {type(criterion['value']).__name__}, pinned {pinned}")
                    folded = criterion["metric"].casefold()
                    spellings.setdefault(folded, set()).add(criterion["metric"])
                    seen.setdefault(folded, {}).setdefault(type(criterion["value"]).__name__, []).append(f"{name}:{role}.{backend}")
    return (pinned_wrong + [f"{metric}: types {sorted(types)}" for metric, types in seen.items() if len(types) > 1]
            + [f"{metric}: spellings {sorted(names)}" for metric, names in spellings.items() if len(names) > 1])


Q1_LOOK_PREFIX = "m16-1243-q1-cpu-look-"
Q1_LOOK_NAME = re.compile(r"m16-1243-q1-cpu-look-(?:paired-|sameframe-)?(fullscreen|windowed)-s([1-9][0-9]*)")


def scale_name_problems(specs: dict) -> list:
    """r7 (adversary pass 7 A2): every Q1 look spec the runner binds, in any folder under legs/, asks for the scale and display mode its own name says."""
    out = []
    for rel, spec in specs.items():
        stem = Path(rel).stem
        match = Q1_LOOK_NAME.fullmatch(stem)
        if match is None and stem.startswith(Q1_LOOK_PREFIX):
            out.append(f"{rel}: a Q1 look name that is not the name grammar (an unrecognised name is never skipped)")
        elif match and (spec.get("scaleFactor"), spec.get("displayMode")) != (int(match.group(2)), match.group(1)):
            out.append(f"{rel}: scaleFactor {spec.get('scaleFactor')!r} displayMode {spec.get('displayMode')!r}")
    return out


# r6 (adversary pass 6 A2, A3, A4): the corpus instrument as a LITERAL, not derived from a file on disk (which a coordinated edit moves with it): the cpu-only,
# fullscreen scale-2, quality-hq Look Assist Cinematic paired-seek still, no disableLookAssist and no acceptedEffectiveScale, the criteria on the cpu branch of
# BOTH roles (a spec with backends [cpu] and criteria on "cuda" reads an empty branch and passes informationally), Boolean true typed as Boolean.
GRADE_CORPUS_PLAY_SECONDS = {"M16-1457": 25, "M16-1456": 16, "M16-1243": 25}


def grade_corpus_golden(rel: str, clip: str, frames: list) -> dict:
    gen_args = {"telemetryArm": "LIGHT", "cpuQuiescenceThresholdPercent": 95, "qualityMode": "hq"}
    if clip != "M16-1243":
        gen_args["playbackConform"] = "off"
    criteria = [{"metric": "lookAssistForced", "op": "eq", "value": True}, {"metric": "lookFlavorReported", "op": "eq", "value": "cinematic"}]
    return {"schema": "mlv-app/dual-venue-leg/v1", "legId": Path(rel).stem, "card": "LOOK-ASSIST-GRADE-REFERENCE-CORPUS-1", "legType": "look", "clipId": clip,
            "playSeconds": GRADE_CORPUS_PLAY_SECONDS[clip], "backends": ["cpu"], "scaleFactor": 2, "displayMode": "fullscreen", "generatorArgs": gen_args,
            "timeouts": {"queueWaitSec": 900, "extraClaimedWaitSec": 600},
            "look": {"contactSheetFrames": 6, "lookFlavor": "cinematic", "pairedSeek": True, "pairedSeekFrames": frames},
            "criteria": {"acceptance": {"cpu": json.loads(json.dumps(criteria))}, "supplementary": {"cpu": json.loads(json.dumps(criteria))}}}


@requires_pwsh
class GradeCorpusLegSpecTests(unittest.TestCase):
    """LOOK-ASSIST-GRADE-REFERENCE-CORPUS-1: three committed look specs that pause Look Assist Cinematic on six known frames of each benchmark clip, so the
    stills can be matched to the owner's graded JPG sequence. Each is the same-frame fullscreen s2 spec with legId, card, clipId and look.pairedSeekFrames
    changed, the frames sit inside the clip's measured pass, and the lease batch's preflight admits all three (production refuses an uncommitted spec)."""

    def test_each_grade_corpus_spec_is_the_sameframe_s2_spec_with_four_fields_changed(self) -> None:
        source = json.loads(SAMEFRAME_SPECS[2].read_text(encoding="utf-8"))
        self.assertEqual(sorted(GRADE_CORPUS_LEGS), sorted(f"legs/{clip.lower()}-grade-corpus-look-seek.json" for clip in GRADE_CORPUS_WINDOWS))
        for rel, (clip, frames) in GRADE_CORPUS_LEGS.items():
            with self.subTest(leg=rel):
                path = DV / rel
                spec = loads_refusing_duplicates(path.read_text(encoding="utf-8"))
                self.assertIsNone(typed_json_diff(spec, grade_corpus_golden(rel, clip, frames)), "r6 (pass 6 A2-A4): the literal instrument, typed")
                n, fps = GRADE_CORPUS_WINDOWS[clip]
                gen_args = dict(source["generatorArgs"], **({"playbackConform": "off"} if fps > 30 else {}))
                play_seconds = round(n / fps)   # the leg's window: 1499 -> 25 s, 960 -> 16 s, 596 -> 25 s
                expected = dict(source, legId=path.stem, card="LOOK-ASSIST-GRADE-REFERENCE-CORPUS-1", clipId=clip, playSeconds=play_seconds, generatorArgs=gen_args,
                                look=dict(source["look"], pairedSeekFrames=frames))
                self.assertEqual(spec, expected, "legId, card, clipId, look.pairedSeekFrames (and a 59.94 fps clip's conform arm and window) are the only differences")
                self.assertIsNone(typed_json_diff(spec, expected), "r6 (sol r5 B1): the same differences in JSON type too (true is not 1, 16 is not 16.0)")
                # r6 (adversary A2): the source is read from disk, so a copy chain moved to scale 4 together passes the comparison above; the instrument is pinned here
                self.assertEqual((spec["scaleFactor"], spec["displayMode"], spec["backends"]), (2, "fullscreen", ["cpu"]), "the corpus runs the fullscreen scale-2 cpu instrument")
                # r2 (pass 3 A2): the window is bounded by what the gate counts (every part), not by KNOWN_CLIP_SOURCE's first-part header frames
                self.assertLessEqual(spec["playSeconds"], clip_seconds(clip), "the window fits the clip (adversary A1)")
                self.assertIsNone(window_overruns_clip(spec))
                self.assertLess(max(frames), KNOWN_CLIP_PLAYED_FRAMES[clip], "every seek frame is a frame the app loads (adversary A2; pass 2 A1)")
                self.assertIsNone(seek_frames_outside_clip(spec))
                self.assertEqual(list(spec), list(source), "the source's keys in the source's order")
                self.assertEqual(list(spec["generatorArgs"]), list(gen_args), "the source's generatorArgs order, playbackConform last")
                self.assertEqual(spec["look"]["lookFlavor"], "cinematic")
                self.assertEqual(frames, [int(n * (k + 0.5) / 6 + 0.5) for k in range(6)], "round(N * (k + 0.5) / 6)")
                self.assertEqual(len(frames), spec["look"]["contactSheetFrames"])
                self.assertEqual(frames, sorted(set(frames)), "strictly ascending")
                self.assertLess(max(frames), spec["playSeconds"] * fps, "inside the measured pass at the clip's native rate")

    def test_r15_venues_json_gives_the_corpus_card_the_roles_of_the_look_assist_cards(self) -> None:
        """r15 (r14 OPEN, B2): receipt validation reads a leg's role from the COMMITTED venues.json (DualVenueRunner.psm1 Get-DvVenueRole), and a card the
        table does not name takes defaultRole (supplementary) on both venues, so r14's three Bachelor legs were recorded role=supplementary. The corpus card plays
        the roles of the Look Assist A/B cards: Bachelor acceptance, Ultra-Magnus supplementary. The row sets the ROLE only: a production receipt is still ADVISORY,
        so its acceptance verdict reads NOT_MEASURED (pass 10 A1, pinned by the next test). (The same-frame s2 spec it
        copies belongs to CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1, which the table does not name; its role is not the corpus's.)"""
        table = json.loads((DV / "venues.json").read_text(encoding="utf-8"))
        self.assertEqual(table["defaultRole"], "supplementary")
        self.assertIn("LOOK-ASSIST-GRADE-REFERENCE-CORPUS-1", table["roles"], "an unnamed card takes defaultRole (supplementary) on both venues")
        self.assertEqual(table["roles"]["LOOK-ASSIST-GRADE-REFERENCE-CORPUS-1"], {"bachelor": "acceptance", "ultra-magnus": "supplementary"})
        for look_card in ("PLAYBACK-LOOK-ASSIST-ONOFF-AB-1", "PLAYBACK-LOOK-ASSIST-ONOFF-AB-ON-PACE-TWIN-1"):
            self.assertEqual(table["roles"]["LOOK-ASSIST-GRADE-REFERENCE-CORPUS-1"], table["roles"][look_card], look_card)
        for rel in GRADE_CORPUS_LEGS:
            with self.subTest(leg=rel):
                self.assertIn(json.loads((DV / rel).read_text(encoding="utf-8"))["card"], table["roles"])

    @requires_windows_pwsh
    def test_r15_a1_the_role_is_not_an_acceptance_verdict_an_advisory_pass_reads_not_measured(self) -> None:
        """r15 (adversary pass 10 A1): the roles row sets the receipt's ROLE only. An acceptance VERDICT needs a VERIFIED receipt, and every production receipt is
        ADVISORY (VENUE_ANCHOR_ABSENT, DUAL-VENUE-PASS-PROVENANCE-1), so a corpus leg's raw PASS on Bachelor reads NOT_MEASURED, as it does for every card. The corpus
        evidence is the paired stills and contact sheets, never an acceptance PASS; this pins that boundary so no readout or PR text can claim more."""
        from tools.repo_hygiene.test_dual_venue_evidence import run_pwsh_json
        proc, got = run_pwsh_json("$r = [pscustomobject]@{ outcome = 'PASS'; legId = 'm16-1456-grade-corpus-look-seek'; venue = [pscustomobject]@{ id = 'bachelor'; role = 'acceptance' } }\n"
                                  "[ordered]@{ advisory = (Get-DvAcceptanceVerdict -Receipt $r -VerificationStatus 'ADVISORY').verdict;\n"
                                  "  none = (Get-DvAcceptanceVerdict -Receipt $r -VerificationStatus '').verdict;\n"
                                  "  verified = (Get-DvAcceptanceVerdict -Receipt $r -VerificationStatus 'VERIFIED').verdict } | ConvertTo-Json -Compress")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(got, {"advisory": "NOT_MEASURED", "none": "NOT_MEASURED", "verified": "PASS"}, "only a VERIFIED receipt is an acceptance verdict")

    @staticmethod
    def paired_seek_specs() -> dict:
        """Every committed leg spec under legs/ whose look block asks for paired stills (look.pairedSeek), the corpus legs and the q1 paired/same-frame legs."""
        out = {}
        for path in sorted((DV / "legs").glob("*.json")):
            spec = json.loads(path.read_text(encoding="utf-8-sig"))
            if isinstance(spec.get("look"), dict) and "pairedSeek" in spec["look"]:
                out[f"legs/{path.name}"] = spec
        return out

    @requires_windows_pwsh
    def test_r15_a2_the_matrix_planner_refuses_every_paired_seek_still_leg_as_a_speed_cell(self) -> None:
        """r15 (adversary pass 10 A2): a legset naming legs/m16-1456-grade-corpus-look-seek.json planned cpu-fullscreen-s2, and the matrix counted its fps as a
        measured speed cell. A look.pairedSeek leg grabs in-pass partner stills during Play (its paused seeks follow the measured session; pass 11 A5), so its
        fps is capture-perturbed and no pace (NO_PACE_TWIN_BY_DESIGN: 'a look
        measurement, never a pace claim'). The planner refuses every such spec -- the three corpus legs and the six q1 paired/same-frame legs, the whole class --
        by the spec it resolves; an ordinary look leg of the same clip still plans (the control)."""
        import shutil
        from tools.repo_hygiene.test_dual_venue_evidence import run_pwsh_json
        specs = self.paired_seek_specs()
        self.assertEqual(len(specs), 9, sorted(specs))
        with tempfile.TemporaryDirectory(prefix="dve-paired-set-") as tmp:
            root = Path(tmp) / "dual-venue"
            shutil.copytree(DV, root)
            sets = {}
            for i, (rel, spec) in enumerate(sorted(specs.items())):
                name = f"paired-{i:02d}"
                sets[name] = rel
                (root / "legsets" / f"{name}.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": name, "card": spec["card"],
                                                                          "clipId": spec["clipId"], "legs": [rel]}), encoding="utf-8")
            control = json.loads((DV / "legs" / "m16-1243-display-fullscreen-s1.json").read_text(encoding="utf-8"))
            (root / "legsets" / "control.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": "control", "card": control["card"],
                                                                       "clipId": control["clipId"], "legs": ["legs/m16-1243-display-fullscreen-s1.json"]}), encoding="utf-8")
            proc, got = run_pwsh_json(f"Import-Module '{root / 'DualVenueRunner.psm1'}' -Force\n"
                                      f"$out = foreach ($f in Get-ChildItem -LiteralPath '{root / 'legsets'}' -Filter 'paired-*.json' | Sort-Object Name) {{\n"
                                      "  try { $p = Get-DvLegSetPlan -LegSetPath $f.FullName; [ordered]@{ set = $f.BaseName; planned = @($p.plan).Count; why = '' } }\n"
                                      "  catch { [ordered]@{ set = $f.BaseName; planned = 0; why = $_.Exception.Message } } }\n"
                                      f"$c = Get-DvLegSetPlan -LegSetPath '{root / 'legsets' / 'control.json'}'\n"
                                      "[ordered]@{ results = @($out); controlPlanned = @($c.plan).Count } | ConvertTo-Json -Compress -Depth 4")
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertEqual(got["controlPlanned"], len(control["backends"]), "the control (an ordinary look leg) still plans one cell per backend")
            self.assertEqual(sorted(r["set"] for r in got["results"]), sorted(sets))
            for res in got["results"]:
                with self.subTest(leg=sets[res["set"]]):
                    self.assertEqual(res["planned"], 0, "the planner accepted a paired-seek still leg as a matrix speed cell")
                    self.assertIn("DVE_LEGSET_INVALID", res["why"])
                    self.assertIn("paired-seek", res["why"])

    @requires_windows_pwsh
    def test_r15_a2_the_matrix_reader_never_turns_a_paired_seek_receipt_into_a_measured_speed_cell(self) -> None:
        """r15 (adversary pass 10 A2), the READER half: a receipt carrying a look.pairedSeek block (any value but a JSON null) yields the outcome and no rates
        whatever plan entry reached it, so a hand-built plan, a baseline row or a legset that slipped the planner never counts it; the same receipt with no
        look.pairedSeek block is read normally (the control)."""
        import hashlib as _hashlib
        from tools.repo_hygiene.test_dual_venue_evidence import run_pwsh_json
        with tempfile.TemporaryDirectory(prefix="dve-paired-row-") as tmp:
            ev = Path(tmp) / "ev"
            (ev / "logs").mkdir(parents=True)
            log = "playback_smoke.summary session=1 presented_fps=24.00 avg_render_work_ms=28.5\n"
            (ev / "logs" / "smoke-run.log").write_text(log, encoding="utf-8", newline="")
            sha = _hashlib.sha256(log.encode("utf-8")).hexdigest()
            cases = {"control-no-look": None, "control-look-without-paired": {"contactSheet": {"count": 6}},
                     "paired-block": {"pairedSeek": {"count": 6, "files": []}}, "paired-empty-object": {"pairedSeek": {}},
                     "paired-true": {"pairedSeek": True}, "paired-string": {"pairedSeek": "yes"}}
            cases_path = Path(tmp) / "cases.json"
            cases_path.write_text(json.dumps(cases), encoding="utf-8")
            proc, got = run_pwsh_json("$cases = Get-Content -Raw -LiteralPath $env:DVE_CASES | ConvertFrom-Json\n"
                                      "$rows = foreach ($p in $cases.PSObject.Properties) {\n"
                                      "  $entry = [pscustomobject]@{ seq = 1; repeat = 1; cellId = 'cpu-fullscreen-s2'; backend = 'cpu'; displayMode = 'fullscreen'; scaleFactor = 2; legId = 'm16-1243-display-fullscreen-s1' }\n"
                                      "  $r = [ordered]@{ outcome = 'PASS'; receiptId = 'rid'; legId = 'm16-1243-display-fullscreen-s1'; evidence = [pscustomobject]@{ localEvidenceDir = $env:DVE_EV; logSha256 = $env:DVE_SHA } }\n"
                                      "  if ($null -ne $p.Value) { $r.look = $p.Value }\n"
                                      "  $row = Get-DvMatrixRow -PlanEntry $entry -Receipt ([pscustomobject]$r) -HostLoad ([pscustomobject]@{ state = 'quiet'; provisional = $false; collected = $true })\n"
                                      "  [ordered]@{ case = $p.Name; outcome = $row.outcome; presentedFps = $row.presentedFps; note = $row.note; measured = (Test-DvMatrixRowMeasured -Row $row) } }\n"
                                      "@($rows) | ConvertTo-Json -Compress -Depth 4 -AsArray",
                                      DVE_CASES=str(cases_path), DVE_EV=str(ev), DVE_SHA=sha)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            by = {r["case"]: r for r in got}
            for case in ("control-no-look", "control-look-without-paired"):
                self.assertEqual(by[case]["presentedFps"], 24.0, f"{case}: the fixture reads a rate for an ordinary receipt")
                self.assertTrue(by[case]["measured"], case)
            for case in ("paired-block", "paired-empty-object", "paired-true", "paired-string"):
                with self.subTest(case=case):
                    self.assertEqual(by[case]["outcome"], "PASS", "the outcome stays visible")
                    self.assertIsNone(by[case]["presentedFps"], "a paired-seek leg's fps is capture-perturbed (in-pass partner grabs): never a measured cell")
                    self.assertFalse(by[case]["measured"])
                    self.assertIn("paired-seek", by[case]["note"])

    @requires_windows_pwsh
    def test_r15_p11_a1_a3_the_planner_refuses_a_null_frame_list_and_still_plans_a_speed_spec_with_a_stray_look_block(self) -> None:
        """r15 (adversary pass 11 A1, A3). A1: legs/m16-1243-speed.json plus look {pairedSeek: true} passes schema and preflight, and the runner ignores a speed
        leg's look block, so the planner must still plan it. A3: the M16-1456 corpus spec with look.pairedSeek false and look.pairedSeekFrames null was admitted
        while execution preflight refuses it (the frame list is not a list); a pairedSeekFrames member counts whatever its value. r16 (pass 12 A1): the same
        speed spec with NO legType member is a speed leg at runtime and plans too; a present legType that is not exactly 'speed' still fails closed."""
        import shutil
        from tools.repo_hygiene.test_dual_venue_evidence import run_pwsh_json
        speed = json.loads((DV / "legs" / "m16-1243-speed.json").read_text(encoding="utf-8"))
        corpus = json.loads((DV / "legs" / "m16-1456-grade-corpus-look-seek.json").read_text(encoding="utf-8"))
        variants = {
            "speed-stray-look": dict(speed, legId="m16-1243-speed-stray-look", look={"contactSheetFrames": 6, "lookFlavor": "classic", "pairedSeek": True}),
            "corpus-null-frames": dict(corpus, legId="m16-1456-grade-corpus-null-frames", look=dict(corpus["look"], pairedSeek=False, pairedSeekFrames=None)),
            "corpus-frames-no-flag": dict(corpus, legId="m16-1456-grade-corpus-frames-no-flag",
                                          look={k: v for k, v in corpus["look"].items() if k != "pairedSeek"}),
            "corpus-null-flag-null-frames": dict(corpus, legId="m16-1456-grade-corpus-null-both", look=dict(corpus["look"], pairedSeek=None, pairedSeekFrames=None)),
            # r16 (adversary pass 12 A1): the shape gate and Invoke-VenueLeg read an ABSENT legType as speed, so this spec plans as the speed spec does
            "speed-no-legtype-stray-look": dict({k: v for k, v in speed.items() if k != "legType"}, legId="m16-1243-speed-no-legtype-stray-look",
                                                look={"contactSheetFrames": 6, "lookFlavor": "classic", "pairedSeek": True}),
            # r16 controls: a PRESENT legType other than exactly 'speed' still fails closed (null and 'Speed' are refused by the shape gate too)
            "speed-null-legtype-stray-look": dict(speed, legId="m16-1243-speed-null-legtype-stray-look", legType=None,
                                                  look={"contactSheetFrames": 6, "lookFlavor": "classic", "pairedSeek": True}),
            "speed-recased-legtype-stray-look": dict(speed, legId="m16-1243-speed-recased-legtype-stray-look", legType="Speed",
                                                     look={"contactSheetFrames": 6, "lookFlavor": "classic", "pairedSeek": True}),
        }
        with tempfile.TemporaryDirectory(prefix="dve-paired-p11-") as tmp:
            root = Path(tmp) / "dual-venue"
            shutil.copytree(DV, root)
            for name, spec in variants.items():
                (root / "legs" / f"{spec['legId']}.json").write_text(json.dumps(spec, indent=2), encoding="utf-8")
                (root / "legsets" / f"p11-{name}.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": f"p11-{name}", "card": spec["card"],
                                                                             "clipId": spec["clipId"], "legs": [f"legs/{spec['legId']}.json"]}), encoding="utf-8")
            proc, got = run_pwsh_json(f"Import-Module '{root / 'DualVenueRunner.psm1'}' -Force\n"
                                      f"$out = foreach ($f in Get-ChildItem -LiteralPath '{root / 'legsets'}' -Filter 'p11-*.json' | Sort-Object Name) {{\n"
                                      "  try { $p = Get-DvLegSetPlan -LegSetPath $f.FullName; [ordered]@{ set = $f.BaseName; planned = @($p.plan).Count; why = '' } }\n"
                                      "  catch { [ordered]@{ set = $f.BaseName; planned = 0; why = $_.Exception.Message } } }\n"
                                      "@($out) | ConvertTo-Json -Compress -Depth 4 -AsArray")
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            by = {r["set"][len("p11-"):]: r for r in got}
            self.assertEqual(sorted(by), sorted(variants))
            self.assertEqual(by["speed-stray-look"]["planned"], len(speed["backends"]), f"A1: a speed spec's look block is ignored by the runner: {by['speed-stray-look']['why']}")
            self.assertEqual(by["speed-no-legtype-stray-look"]["planned"], len(speed["backends"]),
                             f"pass 12 A1: an absent legType is a speed leg at runtime, so its look block is ignored: {by['speed-no-legtype-stray-look']['why']}")
            for name in ("corpus-null-frames", "corpus-frames-no-flag", "corpus-null-flag-null-frames", "speed-null-legtype-stray-look", "speed-recased-legtype-stray-look"):
                with self.subTest(variant=name):
                    self.assertEqual(by[name]["planned"], 0, "A3 (a pairedSeekFrames member) and r16 (a present legType that is not exactly 'speed'): never a matrix speed cell")
                    self.assertIn("paired-seek", by[name]["why"])

    @requires_windows_pwsh
    def test_r15_p11_a2_the_paired_seek_predicate_reads_a_hashtable_receipt_and_the_writers_null_as_not_paired(self) -> None:
        """r15 (adversary pass 11 A2): Get-DvMatrixRow on a receipt read -AsHashtable published 24.0 fps for a paired-seek leg, because the predicate read only
        object properties. The same receipt as a dictionary is now refused; and the receipt writer's own shape for a look leg with no paired stills
        (receipt.look.pairedSeek = null, Invoke-VenueLeg.ps1) is read normally in both forms, so no ordinary look receipt loses its rate."""
        import hashlib as _hashlib
        from tools.repo_hygiene.test_dual_venue_evidence import run_pwsh_json
        writer = (DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8")
        self.assertIn("        pairedSeek = $pairedSeekInfo\n", writer, "the writer's receipt.look.pairedSeek is $pairedSeekInfo, null for a leg with no paired stills")
        self.assertIn("    $pairedSeekInfo = $null\n", writer)
        with tempfile.TemporaryDirectory(prefix="dve-paired-p11-row-") as tmp:
            ev = Path(tmp) / "ev"
            (ev / "logs").mkdir(parents=True)
            log = "playback_smoke.summary session=1 presented_fps=24.00 avg_render_work_ms=28.5\n"
            (ev / "logs" / "smoke-run.log").write_text(log, encoding="utf-8", newline="")
            sha = _hashlib.sha256(log.encode("utf-8")).hexdigest()
            proc, got = run_pwsh_json(
                "$m = Get-Module DualVenueRunner\n"
                "$entry = [pscustomobject]@{ seq = 1; repeat = 1; cellId = 'cpu-fullscreen-s2'; backend = 'cpu'; displayMode = 'fullscreen'; scaleFactor = 2; legId = 'm16-1456-grade-corpus-look-seek' }\n"
                "$hl = [pscustomobject]@{ state = 'quiet'; provisional = $false; collected = $true }\n"
                "function New-R($look, [bool]$dict) { $r = [ordered]@{ outcome = 'PASS'; receiptId = 'r'; legId = 'm16-1456-grade-corpus-look-seek'; look = $look;\n"
                "  evidence = [ordered]@{ localEvidenceDir = $env:DVE_EV; logSha256 = $env:DVE_SHA } }; if ($dict) { $r } else { [pscustomobject]@{ outcome = $r.outcome; receiptId = $r.receiptId; legId = $r.legId; look = $look; evidence = [pscustomobject]$r.evidence } } }\n"
                "$cases = [ordered]@{\n"
                "  'dict-paired' = (New-R ([ordered]@{ legType = 'look'; pairedSeek = [ordered]@{ count = 6; files = @() } }) $true)\n"
                "  'dict-null' = (New-R ([ordered]@{ legType = 'look'; pairedSeek = $null }) $true)\n"
                "  'obj-null' = (New-R ([pscustomobject]@{ legType = 'look'; pairedSeek = $null }) $false)\n"
                "  'obj-paired' = (New-R ([pscustomobject]@{ legType = 'look'; pairedSeek = [pscustomobject]@{ count = 6; files = @() } }) $false) }\n"
                "$rows = foreach ($k in $cases.Keys) { $row = Get-DvMatrixRow -PlanEntry $entry -Receipt $cases[$k] -HostLoad $hl\n"
                "  [ordered]@{ case = $k; presentedFps = $row.presentedFps; measured = (Test-DvMatrixRowMeasured -Row $row); note = [string]$row.note } }\n"
                "$pred = foreach ($look in @(@{ pairedSeek = $false }, @{ pairedSeek = $null }, @{ pairedSeek = $true }, @{ pairedSeek = 0 }, @{ pairedSeekFrames = $null },\n"
                "  [pscustomobject]@{ pairedSeek = $false }, [pscustomobject]@{ pairedSeek = $null }, [pscustomobject]@{ pairedSeekFrames = $null }, [pscustomobject]@{ pairedSeek = 'false' }, $null)) {\n"
                "  [bool](& $m { param($l) Test-DvPairedSeekLook $l } $look) }\n"
                "[ordered]@{ rows = @($rows); pred = @($pred) } | ConvertTo-Json -Compress -Depth 4",
                DVE_EV=str(ev), DVE_SHA=sha)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            by = {r["case"]: r for r in got["rows"]}
            for case in ("dict-null", "obj-null"):
                self.assertEqual(by[case]["presentedFps"], 24.0, f"{case}: the writer's null pairedSeek is no paired leg ({by[case]['note']})")
                self.assertTrue(by[case]["measured"], case)
            for case in ("dict-paired", "obj-paired"):
                with self.subTest(case=case):
                    self.assertIsNone(by[case]["presentedFps"], "a paired-seek receipt never publishes a rate, dictionary or object")
                    self.assertFalse(by[case]["measured"])
                    self.assertIn("paired-seek", by[case]["note"])
            self.assertEqual(got["pred"], [False, False, True, True, True, False, False, True, True, False],
                             "false/null are not paired; true, 0, a string and any pairedSeekFrames member are (dictionary and object alike)")
            # r16 (adversary pass 12 A2): ConvertFrom-Json objects resolve a member name in any letter case, ConvertFrom-Json -AsHashtable dictionaries do not.
            # A receipt naming "PairedSeek", "Look" or "PairedSeekFrames" was refused as an object and published 24.0 fps as a dictionary. Each receipt text
            # is parsed both ways and the two verdicts must agree; a dictionary can also hold two casings of one member (the object parse refuses that text),
            # and then any paired casing refuses the row.
            base = {"outcome": "PASS", "receiptId": "r", "legId": "m16-1456-grade-corpus-look-seek", "evidence": {"localEvidenceDir": str(ev), "logSha256": sha}}
            paired = {"inner-PairedSeek": {"look": {"PairedSeek": {"count": 6}}}, "outer-Look": {"Look": {"pairedSeek": {"count": 6}}},
                      "frames-PairedSeekFrames": {"look": {"PairedSeekFrames": None}}, "all-caps": {"LOOK": {"PAIREDSEEK": True}}}
            controls = {"recased-null": {"Look": {"PairedSeek": None}}, "recased-false": {"look": {"PairedSeek": False}}}
            dict_only = {"two-look-casings": {"look": {"pairedSeek": None}, "Look": {"pairedSeek": {"count": 6}}},
                         "two-paired-casings": {"look": {"pairedSeek": False, "PairedSeek": True}}}
            recased = {name: json.dumps(dict(base, **extra)) for name, extra in {**paired, **controls, **dict_only}.items()}
            # the validator sibling (DualVenueRunner.psm1 Test-DvReceiptValid's look.pairedSeek read): offline mode, no spec bytes, so any paired block it
            # sees is PAIRED_SEEK_NOT_FROM_EVIDENCE; a recased block must be seen in both forms, and two casings in a dictionary are ambiguous
            vbase = {"outcome": "PASS", "admission": {"mode": "offline-test"}}
            valid_cases = {"v-outer-Look": {"Look": {"pairedSeek": {"count": 0, "files": []}}}, "v-inner-PairedSeek": {"look": {"PairedSeek": {"count": 0, "files": []}}},
                           "v-control-null": {"look": {"pairedSeek": None}}, "v-two-look-casings": {"look": {"pairedSeek": None}, "Look": {"pairedSeek": {"count": 0, "files": []}}}}
            vtexts = {name: json.dumps(dict(vbase, **extra)) for name, extra in valid_cases.items()}
            cases_path = Path(tmp) / "recased.json"
            cases_path.write_text(json.dumps({"rows": recased, "valid": vtexts}), encoding="utf-8")
            proc2, got2 = run_pwsh_json(
                "$all = Get-Content -Raw -LiteralPath $env:DVE_RECASED | ConvertFrom-Json -AsHashtable\n"
                "$entry = [pscustomobject]@{ seq = 1; repeat = 1; cellId = 'cpu-fullscreen-s2'; backend = 'cpu'; displayMode = 'fullscreen'; scaleFactor = 2; legId = 'm16-1456-grade-corpus-look-seek' }\n"
                "$hl = [pscustomobject]@{ state = 'quiet'; provisional = $false; collected = $true }\n"
                "function Read-Form([string]$text, [string]$form) { if ($form -eq 'dict') { , ($text | ConvertFrom-Json -AsHashtable) } else { , ($text | ConvertFrom-Json) } }\n"
                "$rows = foreach ($k in $all['rows'].Keys) { foreach ($form in 'dict', 'obj') {\n"
                "  $rc = $null; try { $rc = Read-Form ([string]$all['rows'][$k]) $form } catch { $rc = $null }\n"
                "  if ($null -eq $rc) { [ordered]@{ case = $k; form = $form; parsed = $false; presentedFps = $null; measured = $false; note = '' }; continue }\n"
                "  $row = Get-DvMatrixRow -PlanEntry $entry -Receipt $rc -HostLoad $hl\n"
                "  [ordered]@{ case = $k; form = $form; parsed = $true; presentedFps = $row.presentedFps; measured = (Test-DvMatrixRowMeasured -Row $row); note = [string]$row.note } } }\n"
                "$vrows = foreach ($k in $all['valid'].Keys) { foreach ($form in 'dict', 'obj') {\n"
                "  $rc = $null; try { $rc = Read-Form ([string]$all['valid'][$k]) $form } catch { $rc = $null }\n"
                "  if ($null -eq $rc) { [ordered]@{ case = $k; form = $form; parsed = $false; reasons = '' }; continue }\n"
                "  $v = Test-DvReceiptValid -Receipt $rc -AllowOfflineTestMode\n"
                "  [ordered]@{ case = $k; form = $form; parsed = $true; reasons = (@($v.reasons) -join ' | ') } } }\n"
                "[ordered]@{ rows = @($rows); valid = @($vrows) } | ConvertTo-Json -Compress -Depth 4",
                DVE_RECASED=str(cases_path))
            self.assertEqual(proc2.returncode, 0, proc2.stdout + proc2.stderr)
            rows = {(r["case"], r["form"]): r for r in got2["rows"]}
            for case in paired:
                with self.subTest(recased=case):
                    for form in ("dict", "obj"):
                        self.assertTrue(rows[(case, form)]["parsed"], (case, form))
                        self.assertIsNone(rows[(case, form)]["presentedFps"], f"{case} ({form}): a recased paired-seek member still refuses the rate")
                        self.assertFalse(rows[(case, form)]["measured"], (case, form))
                        self.assertIn("paired-seek", rows[(case, form)]["note"], (case, form))
            for case in controls:
                with self.subTest(recased_control=case):
                    for form in ("dict", "obj"):
                        self.assertEqual(rows[(case, form)]["presentedFps"], 24.0, f"{case} ({form}): a recased null/false pairedSeek is no paired leg ({rows[(case, form)]['note']})")
                        self.assertTrue(rows[(case, form)]["measured"], (case, form))
            for case in {**paired, **controls}:
                self.assertEqual((rows[(case, "dict")]["presentedFps"], rows[(case, "dict")]["measured"]), (rows[(case, "obj")]["presentedFps"], rows[(case, "obj")]["measured"]),
                                 f"{case}: the dictionary and object verdicts agree")
            for case in dict_only:
                with self.subTest(two_casings=case):
                    self.assertFalse(rows[(case, "obj")]["parsed"], "ConvertFrom-Json refuses two casings of one member as an object")
                    self.assertTrue(rows[(case, "dict")]["parsed"])
                    self.assertIsNone(rows[(case, "dict")]["presentedFps"], f"{case}: any paired casing refuses the dictionary row")
                    self.assertFalse(rows[(case, "dict")]["measured"])
            vrows = {(r["case"], r["form"]): r for r in got2["valid"]}
            for case in ("v-outer-Look", "v-inner-PairedSeek"):
                with self.subTest(validator=case):
                    for form in ("dict", "obj"):
                        self.assertIn("PAIRED_SEEK_NOT_FROM_EVIDENCE", vrows[(case, form)]["reasons"], f"{case} ({form}): the validator sees a recased paired block")
            for form in ("dict", "obj"):
                self.assertNotIn("PAIRED_SEEK_", vrows[("v-control-null", form)]["reasons"], f"v-control-null ({form}): a null pairedSeek is no paired block")
            self.assertFalse(vrows[("v-two-look-casings", "obj")]["parsed"])
            self.assertIn("PAIRED_SEEK_MEMBER_AMBIGUOUS", vrows[("v-two-look-casings", "dict")]["reasons"], "two casings of look in a dictionary receipt fail closed")

    @requires_windows_pwsh
    def test_r18_p13_a1_a_look_that_is_not_one_object_is_never_a_speed_cell_and_never_a_valid_receipt(self) -> None:
        """r18 (adversary pass 13 A1): the M16-1456 corpus look wrapped in a one-element JSON array planned cpu-fullscreen-s2 (execution preflight refuses it), and
        a receipt whose look is [{pairedSeek: {...}}] published 24.0 fps, because the predicate found no pairedSeek member on an array. A look that is not ONE
        object (an array, a string, a number) fails closed in the planner, the matrix reader and the validator; a null look and an object look read as before."""
        import hashlib as _hashlib
        import shutil
        from tools.repo_hygiene.test_dual_venue_evidence import run_pwsh_json
        corpus = json.loads((DV / "legs" / "m16-1456-grade-corpus-look-seek.json").read_text(encoding="utf-8"))
        variants = {"look-array": dict(corpus, legId="m16-1456-grade-corpus-look-array", look=[corpus["look"]]),
                    "look-array-no-paired": dict(corpus, legId="m16-1456-grade-corpus-look-array-plain", look=[{"lookFlavor": "cinematic"}]),
                    "look-string": dict(corpus, legId="m16-1456-grade-corpus-look-string", look="cinematic")}
        with tempfile.TemporaryDirectory(prefix="dve-paired-p13-") as tmp:
            root = Path(tmp) / "dual-venue"
            shutil.copytree(DV, root)
            for name, spec in variants.items():
                (root / "legs" / f"{spec['legId']}.json").write_text(json.dumps(spec, indent=2), encoding="utf-8")
                (root / "legsets" / f"p13-{name}.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": f"p13-{name}", "card": spec["card"],
                                                                             "clipId": spec["clipId"], "legs": [f"legs/{spec['legId']}.json"]}), encoding="utf-8")
            ev = Path(tmp) / "ev"
            (ev / "logs").mkdir(parents=True)
            log = "playback_smoke.summary session=1 presented_fps=24.00 avg_render_work_ms=28.5\n"
            (ev / "logs" / "smoke-run.log").write_text(log, encoding="utf-8", newline="")
            sha = _hashlib.sha256(log.encode("utf-8")).hexdigest()
            base = {"outcome": "PASS", "receiptId": "r", "legId": "m16-1456-grade-corpus-look-seek", "evidence": {"localEvidenceDir": str(ev), "logSha256": sha}}
            rows = {"array-paired": dict(base, look=[{"pairedSeek": {"count": 6, "files": []}}]), "array-empty": dict(base, look=[]),
                    "string": dict(base, look="cinematic"), "control-null": dict(base, look=None), "control-object": dict(base, look={"pairedSeek": None})}
            vbase = {"outcome": "PASS", "admission": {"mode": "offline-test"}}
            valid = {"v-array": dict(vbase, look=[{"pairedSeek": {"count": 0, "files": []}}]), "v-string": dict(vbase, look="x"),
                     "v-control-null": dict(vbase, look=None), "v-control-object": dict(vbase, look={"pairedSeek": None})}
            cases_path = Path(tmp) / "p13.json"
            cases_path.write_text(json.dumps({"rows": {k: json.dumps(v) for k, v in rows.items()}, "valid": {k: json.dumps(v) for k, v in valid.items()}}), encoding="utf-8")
            proc, got = run_pwsh_json(
                f"Import-Module '{root / 'DualVenueRunner.psm1'}' -Force\n"
                f"$plans = foreach ($f in Get-ChildItem -LiteralPath '{root / 'legsets'}' -Filter 'p13-*.json' | Sort-Object Name) {{\n"
                "  try { $p = Get-DvLegSetPlan -LegSetPath $f.FullName; [ordered]@{ set = $f.BaseName; planned = @($p.plan).Count; why = '' } }\n"
                "  catch { [ordered]@{ set = $f.BaseName; planned = 0; why = $_.Exception.Message } } }\n"
                "$all = Get-Content -Raw -LiteralPath $env:DVE_P13 | ConvertFrom-Json -AsHashtable\n"
                "$entry = [pscustomobject]@{ seq = 1; repeat = 1; cellId = 'cpu-fullscreen-s2'; backend = 'cpu'; displayMode = 'fullscreen'; scaleFactor = 2; legId = 'm16-1456-grade-corpus-look-seek' }\n"
                "$hl = [pscustomobject]@{ state = 'quiet'; provisional = $false; collected = $true }\n"
                "$rows = foreach ($k in $all['rows'].Keys) { foreach ($form in 'dict', 'obj') {\n"
                "  $t = [string]$all['rows'][$k]; $rc = $(if ($form -eq 'dict') { , ($t | ConvertFrom-Json -AsHashtable) } else { , ($t | ConvertFrom-Json) })\n"
                "  $row = Get-DvMatrixRow -PlanEntry $entry -Receipt $rc -HostLoad $hl\n"
                "  [ordered]@{ case = $k; form = $form; presentedFps = $row.presentedFps; measured = (Test-DvMatrixRowMeasured -Row $row); note = [string]$row.note } } }\n"
                "$vrows = foreach ($k in $all['valid'].Keys) { foreach ($form in 'dict', 'obj') {\n"
                "  $t = [string]$all['valid'][$k]; $rc = $(if ($form -eq 'dict') { , ($t | ConvertFrom-Json -AsHashtable) } else { , ($t | ConvertFrom-Json) })\n"
                "  $v = Test-DvReceiptValid -Receipt $rc -AllowOfflineTestMode\n"
                "  [ordered]@{ case = $k; form = $form; reasons = (@($v.reasons) -join ' | ') } } }\n"
                "[ordered]@{ plans = @($plans); rows = @($rows); valid = @($vrows) } | ConvertTo-Json -Compress -Depth 4",
                DVE_P13=str(cases_path))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        plans = {r["set"][len("p13-"):]: r for r in got["plans"]}
        self.assertEqual(sorted(plans), sorted(variants))
        for name in variants:
            with self.subTest(plan=name):
                self.assertEqual(plans[name]["planned"], 0, f"{name}: a look leg whose look is not one object is never a matrix speed cell")
                self.assertIn("paired-seek", plans[name]["why"])
        by = {(r["case"], r["form"]): r for r in got["rows"]}
        for case in ("array-paired", "array-empty", "string"):
            for form in ("dict", "obj"):
                with self.subTest(row=case, form=form):
                    self.assertIsNone(by[(case, form)]["presentedFps"], f"{case} ({form}): a look that is not one object never publishes a rate")
                    self.assertFalse(by[(case, form)]["measured"])
                    self.assertIn("paired-seek", by[(case, form)]["note"])
        for case in ("control-null", "control-object"):
            for form in ("dict", "obj"):
                self.assertEqual(by[(case, form)]["presentedFps"], 24.0, f"{case} ({form}): {by[(case, form)]['note']}")
                self.assertTrue(by[(case, form)]["measured"], (case, form))
        vby = {(r["case"], r["form"]): r for r in got["valid"]}
        for case in ("v-array", "v-string"):
            for form in ("dict", "obj"):
                self.assertIn("PAIRED_SEEK_MEMBER_AMBIGUOUS", vby[(case, form)]["reasons"], f"{case} ({form}): a look that is not one object fails closed")
        for case in ("v-control-null", "v-control-object"):
            for form in ("dict", "obj"):
                self.assertNotIn("PAIRED_SEEK_", vby[(case, form)]["reasons"], (case, form))

    @requires_windows_pwsh
    def test_r18_p13_a2_a_paired_seek_member_the_receipt_text_names_twice_fails_closed(self) -> None:
        """r18 (adversary pass 13 A2): ConvertFrom-Json keeps only the LAST of two same-name members, so "pairedSeek": null written before (or after) a
        pairedSeek block left the validator ADVISORY and, null last, let the matrix reader count 24.0 fps. The TEXT shows both: a receipt text naming look,
        look.pairedSeek or look.pairedSeekFrames more than once is PAIRED_SEEK_MEMBER_AMBIGUOUS in the validator and never a measured matrix cell, and the
        leg runner and the baseline pass the receipt text to the matrix reader. A text with each member once reads as before (the control)."""
        import hashlib as _hashlib
        from tools.repo_hygiene.test_dual_venue_evidence import run_pwsh_json
        leg_src = (DV / "Invoke-VenueLeg.ps1").read_text(encoding="utf-8")
        base_src = (DV / "Invoke-VenueBaseline.ps1").read_text(encoding="utf-8")
        self.assertIn("Get-DvMatrixRow -PlanEntry $entry -Receipt $legReceipt -HostLoad $legHostLoad -ReceiptText $legReceiptText", leg_src)
        self.assertIn("Get-DvMatrixRow -PlanEntry $entry -Receipt $rc -ReceiptText $rcText", base_src)
        with tempfile.TemporaryDirectory(prefix="dve-paired-p13-a2-") as tmp:
            ev = Path(tmp) / "ev"
            (ev / "logs").mkdir(parents=True)
            log = "playback_smoke.summary session=1 presented_fps=24.00 avg_render_work_ms=28.5\n"
            (ev / "logs" / "smoke-run.log").write_text(log, encoding="utf-8", newline="")
            sha = _hashlib.sha256(log.encode("utf-8")).hexdigest()
            head = json.dumps({"outcome": "PASS", "receiptId": "r", "legId": "m16-1456-grade-corpus-look-seek", "evidence": {"localEvidenceDir": str(ev), "logSha256": sha}})[:-1]
            block = '{"count": 6, "files": []}'
            rows = {"null-last": head + ', "look": {"pairedSeek": ' + block + ', "pairedSeek": null}}',
                    "null-first": head + ', "look": {"pairedSeek": null, "pairedSeek": ' + block + '}}',
                    "two-looks": head + ', "look": {"pairedSeek": ' + block + '}, "look": {"pairedSeek": null}}',
                    "two-frame-lists": head + ', "look": {"pairedSeekFrames": [1], "pairedSeekFrames": null, "pairedSeek": null}}',
                    "control-once": head + ', "look": {"pairedSeek": null}}'}
            vhead = '{"outcome": "PASS", "admission": {"mode": "offline-test"}'
            valid = {"v-null-first": vhead + ', "look": {"pairedSeek": null, "pairedSeek": {"count": 0, "files": []}}}',
                     "v-null-last": vhead + ', "look": {"pairedSeek": {"count": 0, "files": []}, "pairedSeek": null}}',
                     "v-control-once": vhead + ', "look": {"pairedSeek": null}}'}
            cases_path = Path(tmp) / "p13a2.json"
            cases_path.write_text(json.dumps({"rows": rows, "valid": valid}), encoding="utf-8")
            proc, got = run_pwsh_json(
                "$all = Get-Content -Raw -LiteralPath $env:DVE_P13 | ConvertFrom-Json -AsHashtable\n"
                "$entry = [pscustomobject]@{ seq = 1; repeat = 1; cellId = 'cpu-fullscreen-s2'; backend = 'cpu'; displayMode = 'fullscreen'; scaleFactor = 2; legId = 'm16-1456-grade-corpus-look-seek' }\n"
                "$hl = [pscustomobject]@{ state = 'quiet'; provisional = $false; collected = $true }\n"
                "$rows = foreach ($k in $all['rows'].Keys) { $t = [string]$all['rows'][$k]; $rc = $t | ConvertFrom-Json -AsHashtable\n"
                "  $row = Get-DvMatrixRow -PlanEntry $entry -Receipt $rc -HostLoad $hl -ReceiptText $t\n"
                "  [ordered]@{ case = $k; presentedFps = $row.presentedFps; measured = (Test-DvMatrixRowMeasured -Row $row); note = [string]$row.note } }\n"
                "$vrows = foreach ($k in $all['valid'].Keys) { $t = [string]$all['valid'][$k]; $rc = $t | ConvertFrom-Json -AsHashtable\n"
                "  $v = Test-DvReceiptValid -Receipt $rc -AllowOfflineTestMode -ReceiptText $t\n"
                "  [ordered]@{ case = $k; reasons = (@($v.reasons) -join ' | ') } }\n"
                "[ordered]@{ rows = @($rows); valid = @($vrows) } | ConvertTo-Json -Compress -Depth 4",
                DVE_P13=str(cases_path))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        by = {r["case"]: r for r in got["rows"]}
        for case in ("null-last", "null-first", "two-looks", "two-frame-lists"):
            with self.subTest(row=case):
                self.assertIsNone(by[case]["presentedFps"], f"{case}: a paired-seek member named twice in the text never publishes a rate")
                self.assertFalse(by[case]["measured"])
                self.assertIn("paired-seek", by[case]["note"])
        self.assertEqual(by["control-once"]["presentedFps"], 24.0, by["control-once"]["note"])
        self.assertTrue(by["control-once"]["measured"])
        vby = {r["case"]: r for r in got["valid"]}
        for case in ("v-null-first", "v-null-last"):
            self.assertIn("PAIRED_SEEK_MEMBER_AMBIGUOUS", vby[case]["reasons"], f"{case}: the text names look.pairedSeek twice")
        self.assertNotIn("PAIRED_SEEK_", vby["v-control-once"]["reasons"])

    @requires_windows_pwsh
    def test_r19_p14_a1_a_speed_leg_whose_look_is_not_one_object_never_plans_a_cell(self) -> None:
        """r19 (adversary pass 14 A1): pass 11 A1 let a speed leg (legType "speed", or no legType) ignore its look block, so a speed spec whose look is not
        ONE object ([], an array wrapping a block, a string, a number, null) still planned a cell that execution preflight (Get-DvLegSpecShapeRefusal) then
        refuses before generation, and the matrix counted that NO_RECEIPT row as ran. The planner applies preflight's look-container rule to every leg type,
        so each such spec is refused at planning. Control: a speed leg carrying a stray look OBJECT still plans, and preflight admits it."""
        import shutil
        from tools.repo_hygiene.test_dual_venue_evidence import run_pwsh_json
        speed = json.loads((DV / "legs" / "m16-1243-speed.json").read_text(encoding="utf-8"))
        bad_looks = {"empty-array": [], "array-block": [{"lookFlavor": "cinematic"}], "string": "cinematic", "number": 3, "null": None}
        variants = {}
        for typed in ("typed", "untyped"):
            for name, look in {**bad_looks, "control-object": {"lookFlavor": "cinematic"}}.items():
                leg_id = f"m16-1243-speed-p14-{typed}-{name}"
                spec = dict(speed, legId=leg_id, look=look)
                if typed == "untyped":
                    del spec["legType"]
                variants[f"{typed}-{name}"] = spec
        with tempfile.TemporaryDirectory(prefix="dve-paired-p14-") as tmp:
            root = Path(tmp) / "dual-venue"
            shutil.copytree(DV, root)
            for name, spec in variants.items():
                (root / "legs" / f"{spec['legId']}.json").write_text(json.dumps(spec, indent=2), encoding="utf-8")
                (root / "legsets" / f"p14-{name}.json").write_text(json.dumps({"schema": "mlv-app/dual-venue-legset/v1", "legSet": f"p14-{name}", "card": spec["card"],
                                                                             "clipId": spec["clipId"], "legs": [f"legs/{spec['legId']}.json"]}), encoding="utf-8")
            proc, got = run_pwsh_json(
                f"Import-Module '{root / 'DualVenueRunner.psm1'}' -Force\n"
                f"$plans = foreach ($f in Get-ChildItem -LiteralPath '{root / 'legsets'}' -Filter 'p14-*.json' | Sort-Object Name) {{\n"
                f"  $spec = Get-Content -Raw -LiteralPath (Join-Path '{root / 'legs'}' (((Get-Content -Raw -LiteralPath $f.FullName | ConvertFrom-Json).legs[0]) -replace '^legs/', '')) | ConvertFrom-Json\n"
                "  $shape = Get-DvLegSpecShapeRefusal -Spec $spec\n"
                "  try { $p = Get-DvLegSetPlan -LegSetPath $f.FullName -Backend cpu; [ordered]@{ set = $f.BaseName; planned = @($p.plan).Count; why = ''; preflight = [string]$shape } }\n"
                "  catch { [ordered]@{ set = $f.BaseName; planned = 0; why = $_.Exception.Message; preflight = [string]$shape } } }\n"
                "[ordered]@{ plans = @($plans) } | ConvertTo-Json -Compress -Depth 4")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        plans = {r["set"][len("p14-"):]: r for r in got["plans"]}
        self.assertEqual(sorted(plans), sorted(variants))
        for typed in ("typed", "untyped"):
            for name in bad_looks:
                case = plans[f"{typed}-{name}"]
                with self.subTest(plan=f"{typed}-{name}"):
                    self.assertTrue(case["preflight"].startswith("look must be a single JSON object"), f"preflight refuses this look: {case}")
                    self.assertEqual(case["planned"], 0, f"a speed leg whose look is not one object is never a planned cell (preflight refuses it): {case}")
                    self.assertIn("DVE_LEGSET_INVALID", case["why"], case)
                    self.assertIn("has a look that is not one JSON object", case["why"], case)
            control = plans[f"{typed}-control-object"]
            with self.subTest(control=typed):
                self.assertEqual(control["preflight"], "", f"preflight admits a speed leg with a stray look object: {control}")
                self.assertGreater(control["planned"], 0, f"a speed leg with a stray look OBJECT still plans: {control}")

    @requires_windows_pwsh
    def test_r19_p14_a2_an_export_receipt_with_an_ambiguous_look_is_never_valid(self) -> None:
        """r19 (adversary pass 14 A2): Test-DvReceiptValid returned from its export branch (Test-DvExportReceiptValid) BEFORE the paired-seek member checks,
        so an export receipt whose look is an array, names look.pairedSeek in two letter cases, or whose TEXT names look.pairedSeek twice was judged by the export
        evidence alone, with no PAIRED_SEEK_MEMBER_AMBIGUOUS. The checks now run before the branch, for every PASS/FAIL receipt. Control: look null reads as before."""
        from tools.repo_hygiene.test_dual_venue_evidence import run_pwsh_json
        head = '{"outcome": "PASS", "admission": {"mode": "offline-test"}, "export": {"format": "prores"}'
        cases = {"dup-text-null-last": (head + ', "look": {"pairedSeek": {}, "pairedSeek": null}}', "dict"),
                 "dup-text-null-first": (head + ', "look": {"pairedSeek": null, "pairedSeek": {}}}', "dict"),
                 "array": (head + ', "look": [{"pairedSeek": {}}]}', "obj"),
                 "array-dict": (head + ', "look": [{"pairedSeek": {}}]}', "dict"),
                 "two-casings": (head + ', "look": {"pairedSeek": {}, "PairedSeek": null}}', "dict"),
                 "control-null": (head + ', "look": null}', "obj")}
        with tempfile.TemporaryDirectory(prefix="dve-paired-p14-a2-") as tmp:
            cases_path = Path(tmp) / "p14a2.json"
            cases_path.write_text(json.dumps({k: {"text": t, "form": f} for k, (t, f) in cases.items()}), encoding="utf-8")
            proc, got = run_pwsh_json(
                "$all = Get-Content -Raw -LiteralPath $env:DVE_P14 | ConvertFrom-Json -AsHashtable\n"
                "$rows = foreach ($k in $all.Keys) { $t = [string]$all[$k]['text']\n"
                "  $rc = $(if ($all[$k]['form'] -eq 'dict') { , ($t | ConvertFrom-Json -AsHashtable) } else { , ($t | ConvertFrom-Json) })\n"
                "  $v = Test-DvReceiptValid -Receipt $rc -AllowOfflineTestMode -ReceiptText $t\n"
                "  [ordered]@{ case = $k; status = [string]$v.status; legType = [string]$v.legType; reasons = (@($v.reasons) -join ' | ') } }\n"
                "[ordered]@{ rows = @($rows) } | ConvertTo-Json -Compress -Depth 4",
                DVE_P14=str(cases_path))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        by = {r["case"]: r for r in got["rows"]}
        self.assertEqual(sorted(by), sorted(cases))
        for case in cases:
            with self.subTest(export_branch=case):
                self.assertEqual(by[case]["legType"], "export", f"the receipt reached the export branch: {by[case]}")
        for case in ("dup-text-null-last", "dup-text-null-first", "array", "array-dict", "two-casings"):
            with self.subTest(case=case):
                self.assertIn("PAIRED_SEEK_MEMBER_AMBIGUOUS", by[case]["reasons"], f"{case}: an export receipt with an ambiguous look fails closed")
                self.assertEqual(by[case]["status"], "INVALID", by[case])
        self.assertNotIn("PAIRED_SEEK_", by["control-null"]["reasons"], "a null look on an export receipt is no paired block")

    @requires_windows_pwsh
    def test_r19_p14_a3_receipt_text_the_strict_reader_cannot_read_never_supplies_a_matrix_rate(self) -> None:
        """r19 (adversary pass 14 A3): a receipt text holding a lone surrogate escape ("\\ud800") parses under System.Text.Json, so the paired-seek text facts
        read it as readable and the matrix reader counted 24.0 fps, while the validator types the same text DISPLAY_PATH_TEXT_UNREADABLE. The paired-seek facts
        now apply the same strict readability check (Test-DvJsonTextReadable), so such a text is never a measured cell. Control: the text without it counts."""
        import hashlib as _hashlib
        from tools.repo_hygiene.test_dual_venue_evidence import run_pwsh_json
        with tempfile.TemporaryDirectory(prefix="dve-paired-p14-a3-") as tmp:
            ev = Path(tmp) / "ev"
            (ev / "logs").mkdir(parents=True)
            log = "playback_smoke.summary session=1 presented_fps=24.00 avg_render_work_ms=28.5\n"
            (ev / "logs" / "smoke-run.log").write_text(log, encoding="utf-8", newline="")
            sha = _hashlib.sha256(log.encode("utf-8")).hexdigest()
            head = json.dumps({"outcome": "PASS", "receiptId": "r", "legId": "m16-1456-grade-corpus-look-seek", "evidence": {"localEvidenceDir": str(ev), "logSha256": sha}})[:-1]
            rows = {"lone-surrogate-in-look": head + ', "look": {"pairedSeek": null, "note": "\\ud800"}}',
                    "lone-surrogate-at-root": head + ', "note": "\\udfff", "look": {"pairedSeek": null}}',
                    "control-pair": head + ', "look": {"pairedSeek": null, "note": "\\ud83d\\ude00"}}',
                    "control-plain": head + ', "look": {"pairedSeek": null, "note": "x"}}'}
            cases_path = Path(tmp) / "p14a3.json"
            cases_path.write_text(json.dumps(rows), encoding="utf-8")
            proc, got = run_pwsh_json(
                "$all = Get-Content -Raw -LiteralPath $env:DVE_P14 | ConvertFrom-Json -AsHashtable\n"
                "$entry = [pscustomobject]@{ seq = 1; repeat = 1; cellId = 'cpu-fullscreen-s2'; backend = 'cpu'; displayMode = 'fullscreen'; scaleFactor = 2; legId = 'm16-1456-grade-corpus-look-seek' }\n"
                "$hl = [pscustomobject]@{ state = 'quiet'; provisional = $false; collected = $true }\n"
                "$rows = foreach ($k in $all.Keys) { $t = [string]$all[$k]; $rc = $t | ConvertFrom-Json -AsHashtable\n"
                "  $row = Get-DvMatrixRow -PlanEntry $entry -Receipt $rc -HostLoad $hl -ReceiptText $t\n"
                "  $v = Test-DvReceiptValid -Receipt $rc -AllowOfflineTestMode -ReceiptText $t\n"
                "  [ordered]@{ case = $k; presentedFps = $row.presentedFps; measured = (Test-DvMatrixRowMeasured -Row $row); note = [string]$row.note; reasons = (@($v.reasons) -join ' | ') } }\n"
                "[ordered]@{ rows = @($rows) } | ConvertTo-Json -Compress -Depth 4",
                DVE_P14=str(cases_path))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        by = {r["case"]: r for r in got["rows"]}
        for case in ("lone-surrogate-in-look", "lone-surrogate-at-root"):
            with self.subTest(case=case):
                self.assertIn("DISPLAY_PATH_TEXT_UNREADABLE", by[case]["reasons"], f"{case}: the validator's strict reader refuses this text")
                self.assertIsNone(by[case]["presentedFps"], f"{case}: a text the strict reader cannot read never supplies a matrix rate")
                self.assertFalse(by[case]["measured"], by[case])
        for case in ("control-pair", "control-plain"):
            with self.subTest(control=case):
                self.assertNotIn("DISPLAY_PATH_TEXT_UNREADABLE", by[case]["reasons"], by[case])
                self.assertEqual(by[case]["presentedFps"], 24.0, by[case]["note"])
                self.assertTrue(by[case]["measured"], by[case])

    @requires_windows_pwsh
    def test_r19_p15_a1_two_casings_of_look_or_paired_seek_in_a_dictionary_receipt_are_never_a_measured_cell(self) -> None:
        """r19 (adversary pass 15 A1): a ConvertFrom-Json -AsHashtable receipt is case-sensitive, so it can hold `look` and `Look`, or `pairedSeek` and
        `PairedSeek` in one look. With every value null or false, and no -ReceiptText, Get-DvMatrixRow found no paired block and counted the rate, while the
        validator types the same receipt PAIRED_SEEK_MEMBER_AMBIGUOUS. Two casings of either member are ambiguous in the matrix reader too (and in
        Test-DvPairedSeekLook, its sibling), whatever their values. Control: one casing of each, null or false, still counts."""
        import hashlib as _hashlib
        from tools.repo_hygiene.test_dual_venue_evidence import run_pwsh_json
        with tempfile.TemporaryDirectory(prefix="dve-paired-p15-a1-") as tmp:
            ev = Path(tmp) / "ev"
            (ev / "logs").mkdir(parents=True)
            log = "playback_smoke.summary session=1 presented_fps=24.00 avg_render_work_ms=28.5\n"
            (ev / "logs" / "smoke-run.log").write_text(log, encoding="utf-8", newline="")
            sha = _hashlib.sha256(log.encode("utf-8")).hexdigest()
            head = json.dumps({"outcome": "PASS", "receiptId": "r", "evidence": {"localEvidenceDir": str(ev), "logSha256": sha}})[:-1]
            rows = {"two-look-casings": head + ', "look": {"pairedSeek": null}, "Look": {"pairedSeek": false}}',
                    "two-paired-casings-false-null": head + ', "look": {"pairedSeek": false, "PairedSeek": null}}',
                    "two-paired-casings-null-null": head + ', "look": {"pairedSeek": null, "PAIREDSEEK": null}}',
                    "control-null": head + ', "look": {"pairedSeek": null}}',
                    "control-false-recased": head + ', "Look": {"PairedSeek": false}}'}
            cases_path = Path(tmp) / "p15a1.json"
            cases_path.write_text(json.dumps(rows), encoding="utf-8")
            proc, got = run_pwsh_json(
                "$all = Get-Content -Raw -LiteralPath $env:DVE_P15 | ConvertFrom-Json -AsHashtable\n"
                "$entry = [pscustomobject]@{ seq = 1; repeat = 1; cellId = 'cpu-fullscreen-s2'; backend = 'cpu'; displayMode = 'fullscreen'; scaleFactor = 2; legId = 'm16-1243-speed' }\n"
                "$hl = [pscustomobject]@{ state = 'quiet'; provisional = $false; collected = $true }\n"
                "$rows = foreach ($k in $all.Keys) { $t = [string]$all[$k]; $rc = $t | ConvertFrom-Json -AsHashtable\n"
                "  $row = Get-DvMatrixRow -PlanEntry $entry -Receipt $rc -HostLoad $hl\n"
                "  $looks = @($rc.Keys | Where-Object { $_ -ieq 'look' })\n"
                "  $pred = @($looks | ForEach-Object { & (Get-Module DualVenueRunner) { param($l) Test-DvPairedSeekLook $l } $rc[$_] })\n"
                "  [ordered]@{ case = $k; presentedFps = $row.presentedFps; measured = (Test-DvMatrixRowMeasured -Row $row); note = [string]$row.note; paired = @($pred) } }\n"
                "[ordered]@{ rows = @($rows) } | ConvertTo-Json -Compress -Depth 4",
                DVE_P15=str(cases_path))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        by = {r["case"]: r for r in got["rows"]}
        self.assertEqual(sorted(by), sorted(rows))
        for case in ("two-look-casings", "two-paired-casings-false-null", "two-paired-casings-null-null"):
            with self.subTest(case=case):
                self.assertIsNone(by[case]["presentedFps"], f"{case}: two casings of a paired-seek member never supply a matrix rate ({by[case]['note']})")
                self.assertFalse(by[case]["measured"], by[case])
                self.assertIn("paired-seek", by[case]["note"], by[case])
        for case in ("two-paired-casings-false-null", "two-paired-casings-null-null"):
            self.assertEqual(by[case]["paired"], [True], f"{case}: Test-DvPairedSeekLook fails closed on two pairedSeek casings")
        for case in ("control-null", "control-false-recased"):
            with self.subTest(control=case):
                self.assertEqual(by[case]["presentedFps"], 24.0, by[case]["note"])
                self.assertTrue(by[case]["measured"], by[case])
                self.assertEqual(by[case]["paired"], [False], by[case])

    @requires_windows_pwsh
    def test_r20_p16_a1_a_string_criterion_is_met_only_by_a_string_differential(self) -> None:
        """r20 (adversary pass 16 A1): Test-DvCriteria compared a string criterion with PowerShell's coercive -eq, so a summary lookFlavorReported of the Boolean
        true met the corpus legs' lookFlavorReported eq "cinematic" (`$true -eq 'cinematic'` converts the string to a Boolean) and the runner wrote a raw PASS for a
        run that reported no flavour. Differential: every (op, criterion value, metric value) of a generated table is judged by the evaluator and by an exact
        Python oracle (a Boolean criterion is met only by a Boolean, a string criterion only by a string, and r21 (adversary pass 18 A1) ORDINALLY: PowerShell's
        culture -eq ignores case and ignorable code points, so "cine<U+00AD>matic" met "cinematic"). Then the three corpus specs' own criteria: a Boolean, an
        array or a soft-hyphenated flavour fails, the string "cinematic" passes (the control)."""
        from tools.repo_hygiene.test_dual_venue_evidence import run_pwsh_json
        wants = ["cinematic", "classic", "", "ok", "0xFFFFF", True, False]
        actuals = [True, False, 0, 1, 2.5, "cinematic", "CINEMATIC", "Cinematic", "classic", "", "True", "False", "0", ["cinematic"], [True],
                   "cine­matic", "­cinematic", "cinematic‍", "cinem​atic", "claſſic", "OK", "0xfffff", "­"]

        def oracle(op: str, want, actual) -> bool:
            if isinstance(want, bool):
                same = type(actual) is bool and actual == want
                return same if op == "eq" else (type(actual) is bool and actual != want)
            same = type(actual) is str and actual == want
            return same if op == "eq" else (type(actual) is str and actual != want)

        cases = [{"op": op, "want": w, "actual": a} for op in ("eq", "ne") for w in wants for a in actuals]
        corpus = {rel: json.loads((DV / rel).read_text(encoding="utf-8"))["criteria"] for rel in GRADE_CORPUS_LEGS}
        flavours = {"bool-true": True, "array": ["cinematic"], "classic": "classic", "control-cinematic": "cinematic",
                    "p18-a1-soft-hyphen": "cine­matic", "p18-a1-capital": "Cinematic", "p18-a1-zero-width-joiner": "cinematic‍"}
        with tempfile.TemporaryDirectory(prefix="dve-paired-p16-a1-") as tmp:
            cases_path = Path(tmp) / "p16a1.json"
            cases_path.write_text(json.dumps({"cases": cases, "corpus": corpus, "flavours": flavours}), encoding="utf-8")
            proc, got = run_pwsh_json(
                "$all = Get-Content -Raw -LiteralPath $env:DVE_P16 | ConvertFrom-Json\n"
                "$res = & (Get-Module DualVenueRunner) { param($all)\n"
                "  $d = foreach ($c in $all.cases) { $m = [pscustomobject]@{ x = $c.actual }\n"
                "    $v = Test-DvCriteria -Criteria @([pscustomobject]@{ metric = 'x'; op = $c.op; value = $c.want }) -Metrics $m; [bool]$v.pass }\n"
                "  $s = foreach ($leg in $all.corpus.PSObject.Properties) { foreach ($role in 'acceptance', 'supplementary') { foreach ($fl in $all.flavours.PSObject.Properties) {\n"
                "    $m = [pscustomobject]@{ lookAssistForced = $true; lookFlavorReported = $fl.Value }\n"
                "    [ordered]@{ leg = $leg.Name; role = $role; flavour = $fl.Name; pass = [bool](Test-DvCriteria -Criteria $leg.Value.$role.cpu -Metrics $m).pass } } } }\n"
                "  [ordered]@{ diff = @($d); specs = @($s) } } $all\n"
                "$res | ConvertTo-Json -Compress -Depth 5",
                DVE_P16=str(cases_path))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(len(got["diff"]), len(cases))
        mismatches = [(c["op"], c["want"], c["actual"], got_pass) for c, got_pass in zip(cases, got["diff"]) if got_pass != oracle(c["op"], c["want"], c["actual"])]
        self.assertEqual(mismatches, [], "Test-DvCriteria eq/ne disagree with the typed oracle")
        self.assertEqual(len(got["specs"]), len(GRADE_CORPUS_LEGS) * 2 * len(flavours))
        for row in got["specs"]:
            with self.subTest(leg=row["leg"], role=row["role"], flavour=row["flavour"]):
                self.assertEqual(row["pass"], row["flavour"] == "control-cinematic", "only the string cinematic meets lookFlavorReported eq cinematic")

    @requires_windows_pwsh
    def test_r20_p16_a2_the_baseline_takes_no_figure_from_a_receipt_the_matrix_refuses(self) -> None:
        """r20 (adversary pass 16 A2): a quiet PASS receipt whose look carries look.pairedSeek=null and a single look.pairedSeekFrames=null is refused by the
        matrix reader (a pairedSeekFrames member counts whatever its value), but the venue baseline's Get-RowFigures still built an fps map, copied the receipt's
        other rates and counted the row as measured. The refusal is ONE helper, Get-DvMatrixSpeedCellRefusal: it agrees with Get-DvMatrixRow on every case, and
        Get-RowFigures consults it and returns no figure before it builds the fps map. Control: look.pairedSeek=null alone is no refusal and keeps its rate."""
        import hashlib as _hashlib
        from tools.repo_hygiene.test_dual_venue_evidence import run_pwsh_json
        base_src = (DV / "Invoke-VenueBaseline.ps1").read_text(encoding="utf-8")
        body = base_src[base_src.index("function Get-RowFigures"):]
        body = body[:body.index("\n}\n")]
        call = "Get-DvMatrixSpeedCellRefusal -PlanEntry $entry -Receipt $rc -ReceiptText $rcText"
        self.assertIn(call, body, "the baseline consults the matrix's refusal")
        refusal_at = body.index(call)
        self.assertLess(refusal_at, body.index("$f.fps = [ordered]"), "the refusal is judged before any fps map is built")
        refusal_line = body[refusal_at:].split("\n", 2)[1]
        self.assertIn("return $f", refusal_line, "a refused receipt returns with no figure")
        self.assertIn("$f.noFigure =", refusal_line)
        with tempfile.TemporaryDirectory(prefix="dve-paired-p16-a2-") as tmp:
            ev = Path(tmp) / "ev"
            (ev / "logs").mkdir(parents=True)
            log = "playback_smoke.summary session=1 presented_fps=24.00 avg_render_work_ms=28.5\n"
            (ev / "logs" / "smoke-run.log").write_text(log, encoding="utf-8", newline="")
            sha = _hashlib.sha256(log.encode("utf-8")).hexdigest()
            head = json.dumps({"outcome": "PASS", "receiptId": "r", "legId": "m16-1243-look", "metrics": {"cpuPaceTimelineFps": 23.9},
                               "evidence": {"localEvidenceDir": str(ev), "logSha256": sha}})[:-1]
            rows = {"frames-null": head + ', "look": {"pairedSeek": null, "pairedSeekFrames": null}}',
                    "frames-empty": head + ', "look": {"pairedSeek": null, "pairedSeekFrames": []}}',
                    "paired-true": head + ', "look": {"pairedSeek": true}}',
                    "text-twice": head + ', "look": {"pairedSeek": null, "pairedSeek": null}}',
                    "control-null": head + ', "look": {"pairedSeek": null}}',
                    "control-no-look": head + '}'}
            cases_path = Path(tmp) / "p16a2.json"
            cases_path.write_text(json.dumps(rows), encoding="utf-8")
            proc, got = run_pwsh_json(
                "$all = Get-Content -Raw -LiteralPath $env:DVE_P16 | ConvertFrom-Json -AsHashtable\n"
                "$entry = [pscustomobject]@{ seq = 1; repeat = 1; cellId = 'm16-1243-look'; backend = 'cpu'; displayMode = 'fullscreen'; scaleFactor = 1 }\n"
                "$hl = [pscustomobject]@{ state = 'quiet'; provisional = $false; collected = $true }\n"
                "$out = foreach ($k in $all.Keys) { $t = [string]$all[$k]; foreach ($form in 'dict', 'obj') {\n"
                "  $rc = $(if ($form -eq 'dict') { $t | ConvertFrom-Json -AsHashtable } else { try { $t | ConvertFrom-Json } catch { $t | ConvertFrom-Json -AsHashtable } })\n"
                "  $why = Get-DvMatrixSpeedCellRefusal -PlanEntry $entry -Receipt $rc -ReceiptText $t\n"
                "  $row = Get-DvMatrixRow -PlanEntry $entry -Receipt $rc -HostLoad $hl -ReceiptText $t\n"
                "  [ordered]@{ case = $k; form = $form; why = [string]$why; presentedFps = $row.presentedFps; note = [string]$row.note } } }\n"
                "[ordered]@{ rows = @($out) } | ConvertTo-Json -Compress -Depth 4",
                DVE_P16=str(cases_path))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        by = {(r["case"], r["form"]): r for r in got["rows"]}
        self.assertEqual(len(by), len(rows) * 2)
        for (case, form), r in by.items():
            with self.subTest(case=case, form=form):
                if case.startswith("control-"):
                    self.assertEqual(r["why"], "", r)
                    self.assertEqual(r["presentedFps"], 24.0, r)
                else:
                    self.assertIn("never a measured speed cell", r["why"], r)
                    self.assertIsNone(r["presentedFps"], r)
                    self.assertEqual(r["note"], r["why"], "the matrix row and the baseline read one refusal")

    @requires_windows_pwsh
    def test_r20_p16_a3_two_casings_of_paired_seek_frames_in_a_dictionary_receipt_fail_closed(self) -> None:
        """r20 (adversary pass 16 A3): the validator's parsed-receipt check counted casings of look and look.pairedSeek but not look.pairedSeekFrames, so a
        ConvertFrom-Json -AsHashtable receipt with {"pairedSeekFrames": null, "PairedSeekFrames": []} and no -ReceiptText passed the member check (the text
        check sees only a member named twice in one casing). Two casings of pairedSeekFrames are PAIRED_SEEK_MEMBER_AMBIGUOUS, under either casing of look.
        Control: one casing of pairedSeekFrames is not ambiguous."""
        from tools.repo_hygiene.test_dual_venue_evidence import run_pwsh_json
        vhead = '{"outcome": "PASS", "admission": {"mode": "offline-test"}'
        valid = {"null-and-empty": vhead + ', "look": {"pairedSeekFrames": null, "PairedSeekFrames": []}}',
                 "list-and-null-recased-look": vhead + ', "Look": {"pairedSeekFrames": [80], "PAIREDSEEKFRAMES": null}}',
                 "two-lists": vhead + ', "look": {"pairedSeek": null, "pairedSeekFrames": [1], "pairedseekframes": [2]}}',
                 "control-one-null": vhead + ', "look": {"pairedSeekFrames": null}}',
                 "control-one-recased": vhead + ', "look": {"PairedSeekFrames": [80]}}'}
        with tempfile.TemporaryDirectory(prefix="dve-paired-p16-a3-") as tmp:
            cases_path = Path(tmp) / "p16a3.json"
            cases_path.write_text(json.dumps(valid), encoding="utf-8")
            proc, got = run_pwsh_json(
                "$all = Get-Content -Raw -LiteralPath $env:DVE_P16 | ConvertFrom-Json -AsHashtable\n"
                "$out = foreach ($k in $all.Keys) { $rc = [string]$all[$k] | ConvertFrom-Json -AsHashtable\n"
                "  $v = Test-DvReceiptValid -Receipt $rc -AllowOfflineTestMode\n"
                "  [ordered]@{ case = $k; status = [string]$v.status; reasons = (@($v.reasons) -join ' | ') } }\n"
                "[ordered]@{ valid = @($out) } | ConvertTo-Json -Compress -Depth 4",
                DVE_P16=str(cases_path))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        by = {r["case"]: r for r in got["valid"]}
        self.assertEqual(sorted(by), sorted(valid))
        for case in ("null-and-empty", "list-and-null-recased-look", "two-lists"):
            with self.subTest(case=case):
                self.assertIn("PAIRED_SEEK_MEMBER_AMBIGUOUS", by[case]["reasons"], by[case])
                self.assertIn("pairedSeekFrames", by[case]["reasons"], by[case])
                self.assertEqual(by[case]["status"], "INVALID", by[case])
        for case in ("control-one-null", "control-one-recased"):
            with self.subTest(control=case):
                self.assertNotIn("PAIRED_SEEK_MEMBER_AMBIGUOUS", by[case]["reasons"], by[case])

    def test_r6_a2_the_scale_in_every_q1_look_spec_name_is_the_scale_the_spec_asks_for(self) -> None:
        """Adversary A2 (pass 5): the copy tests derive each spec from another file on disk, so scaleFactor 4 set in every file of a chain stayed green while
        the corpus (and the paired and same-frame arms) asked the app for scale 4. Every m16-1243-q1-cpu-look-*-s<N> spec -- source, paired, same-frame -- and
        the three corpus files say scale N in their own name or title: scaleFactor is N, and the display mode is the name's."""
        q1 = {rel: spec for rel, spec in self.tracked_specs().items() if Q1_LOOK_NAME.fullmatch(Path(rel).stem)}
        self.assertEqual(len(q1), 10, sorted(q1))
        self.assertEqual(scale_name_problems(q1), [])
        for rel, spec in q1.items():
            with self.subTest(spec=rel):
                self.assertIs(type(spec["scaleFactor"]), int)
        for rel in GRADE_CORPUS_LEGS:
            self.assertEqual(json.loads((DV / rel).read_text(encoding="utf-8"))["scaleFactor"], 2, rel)

    def corpus_specs(self) -> dict:
        return {rel: loads_refusing_duplicates((DV / rel).read_text(encoding="utf-8")) for rel in GRADE_CORPUS_LEGS}

    def test_r6_a1_a_duplicate_member_in_the_committed_text_is_refused_by_the_loader_and_by_production_preflight(self) -> None:
        """Adversary pass 6 A1: "playSeconds":17,"playSeconds":16 reads as 16 through json.loads and json.dumps, so the old preflight test probed repaired bytes
        while the lease batch (Find-VenueJsonDuplicateMember) refuses the text. The loader refuses it, and the probe now writes the raw text and sees the refusal."""
        text = (DV / "legs" / "m16-1456-grade-corpus-look-seek.json").read_text(encoding="utf-8")
        self.assertEqual(text.count('"playSeconds": 16,'), 1)
        for name, dup in (("exact", text.replace('"playSeconds": 16,', '"playSeconds": 17, "playSeconds": 16,')),
                          ("case", text.replace('"playSeconds": 16,', '"playSeconds": 16, "PlaySeconds": 16,'))):
            with self.subTest(duplicate=name):
                with self.assertRaises(ValueError):
                    loads_refusing_duplicates(dup)
                self.assertEqual(json.loads(dup)["playSeconds"], 16, "json.loads repairs it, which is why the loader exists")
        rows = run_preflight_probe(self, {"intact": (text, ""), "exact-dup": (text.replace('"playSeconds": 16,', '"playSeconds": 17, "playSeconds": 16,'), "")})
        self.assertEqual(rows["intact"][0], "", rows["intact"][1])
        self.assertNotEqual(rows["exact-dup"][0], "", "production preflight must refuse a spec text with a duplicate member")

    def test_r6_a1_no_spec_under_legs_carries_a_duplicate_member(self) -> None:
        """Sweep of the class over every tracked leg spec (the lease batch refuses such a text before a lease opens)."""
        from tools.repo_hygiene.test_leg_play_seconds_within_clip import leg_spec_files
        files = leg_spec_files()
        self.assertGreater(len(files), 100)
        for path in files:
            try:
                loads_refusing_duplicates(path.read_text(encoding="utf-8"))
            except ValueError as exc:
                self.fail(f"{path.name}: {exc}")

    def test_r6_a2_a4_the_golden_refuses_a_moved_branch_a_conflicting_arg_and_a_scale_override(self) -> None:
        """Adversary pass 6 A2 (criteria.supplementary.cpu renamed cuda: the cpu branch reads empty and passes informationally), A3 (generatorArgs.disableLookAssist
        beside a forced look: the generator refuses the job) and A4 (acceptedEffectiveScale {cpu: 1} makes the accepted scale 1): each mutation of each corpus spec
        is a difference from the literal instrument."""
        for rel, (clip, frames) in GRADE_CORPUS_LEGS.items():
            golden = grade_corpus_golden(rel, clip, frames)
            self.assertEqual(typed_json_diff(json.loads((DV / rel).read_text(encoding="utf-8")), golden), None, rel)
            mutants = {}
            for role in ("acceptance", "supplementary"):
                moved = json.loads(json.dumps(golden))
                moved["criteria"][role] = {"cuda": moved["criteria"][role].pop("cpu")}
                mutants[f"{role} cpu->cuda"] = moved
                extra = json.loads(json.dumps(golden))
                extra["criteria"][role]["cuda"] = []
                mutants[f"{role} extra cuda branch"] = extra
            mutants["disableLookAssist"] = dict(golden, generatorArgs=dict(golden["generatorArgs"], disableLookAssist=True))
            mutants["acceptedEffectiveScale"] = dict(golden, acceptedEffectiveScale={"cpu": 1})
            mutants["scale 4"] = dict(golden, scaleFactor=4)
            for name, mutant in mutants.items():
                with self.subTest(leg=rel, mutation=name):
                    self.assertIsNotNone(typed_json_diff(mutant, golden))

    def test_r6_a5_every_metric_has_one_criterion_type_across_every_tracked_leg_and_lookassistforced_is_boolean(self) -> None:
        """Adversary pass 6 A5: the Q1 copy tests derive each spec from another file on disk, so a numeric 1 spelled in a whole copy chain stayed green while the
        evaluator reads a numeric criterion coercively (numeric telemetry 1 then satisfies it). Swept over EVERY tracked leg, not just the corpus: a metric's
        criterion value has one JSON type everywhere (a Boolean metric is never spelled 1 or 0 in one file), and lookAssistForced is Boolean in all of them."""
        specs = self.tracked_specs()
        self.assertEqual(criterion_census_problems(specs), [], "a metric whose criterion value changes JSON type, or whose name changes spelling, between specs")
        forced = [c["value"] for spec in specs.values() for per in (spec.get("criteria") or {}).values() for crits in per.values() for c in crits
                  if c["metric"].casefold() == "lookassistforced"]
        self.assertTrue(all(v is True or v is False for v in forced))
        self.assertGreater(len(forced), 500)

    def tracked_specs(self) -> dict:
        from tools.repo_hygiene.test_leg_play_seconds_within_clip import LEGS, leg_spec_files
        return {p.relative_to(LEGS).as_posix(): json.loads(p.read_text(encoding="utf-8")) for p in leg_spec_files()}

    def test_r7_a1_the_metric_census_reads_names_as_the_runtime_does_and_refuses_a_respelt_metric(self) -> None:
        """Adversary pass 7 A1: the runtime looks a metric up by property name ignoring case, so lookAssistForced eq true respelt LOOKASSISTFORCED eq 1 (and
        cpuFrames eq 0 respelt CPUFRAMES eq false) is the same measurement judged by another type, and an exact-case census sees two unrelated metrics."""
        specs = self.tracked_specs()
        self.assertEqual(criterion_census_problems(specs), [])
        for name, old, new, value in (("m16-1243-q1-cpu-look-windowed-s4.json", "lookAssistForced", "LOOKASSISTFORCED", 1),
                                      ("m16-1243-q1-cpu-look-paired-windowed-s4.json", "lookAssistForced", "LOOKASSISTFORCED", 1),
                                      ("m16-1243-speed.json", "cpuFrames", "CPUFRAMES", False)):
            with self.subTest(spec=name, metric=old):
                mutated = {k: json.loads(json.dumps(v)) for k, v in specs.items()}
                hits = [c for per in mutated[name]["criteria"].values() for crits in per.values() for c in crits if c["metric"] == old]
                self.assertTrue(hits, "the spec carries that metric")
                for criterion in hits:
                    criterion["metric"], criterion["value"] = new, value
                self.assertNotEqual(criterion_census_problems(mutated), [], f"{old} respelt {new} with value {value!r} must be refused")

    def test_r7_a2_the_scale_name_census_reaches_a_runner_bound_spec_in_a_nested_folder_and_legs_is_flat(self) -> None:
        """Adversary pass 7 A2: the runner binds every committed file under legs/, nested folders included, and ~20 inventories glob only the top level. A copy of
        a scale-4 spec named ...-s1.json in legs/published/ asks for the wrong scale unseen. The census now reads the nested name, and legs/ holds no nested file
        at all, which closes every flat inventory at once."""
        from tools.repo_hygiene.test_leg_play_seconds_within_clip import LEGS, leg_spec_files
        specs = self.tracked_specs()
        self.assertEqual(scale_name_problems(specs), [])
        q1 = {k: v for k, v in specs.items() if Q1_LOOK_NAME.fullmatch(Path(k).stem)}
        self.assertEqual(len(q1), 10, sorted(q1))
        nested = dict(specs)
        nested["published/m16-1243-q1-cpu-look-paired-windowed-s1.json"] = json.loads(json.dumps(specs["m16-1243-q1-cpu-look-paired-windowed-s4.json"]))
        self.assertNotEqual(scale_name_problems(nested), [], "a nested ...-s1 spec holding scale 4 must be refused")
        self.assertEqual([p.relative_to(LEGS).as_posix() for p in leg_spec_files() if p.parent != LEGS], [], "legs/ is flat: no runner-bound spec in a subfolder")

    def test_r7_p8_a1_a_q1_look_name_is_either_a_recognised_scale_name_or_refused(self) -> None:
        """Adversary pass 8 A1: a flat m16-1243-q1-cpu-look-paired-windowed-s16.json holding scale 4 slipped past a single-digit name pattern (the row was dropped,
        the count stayed ten). Any spec under the Q1 look prefix must match the whole name grammar (any number of digits) and then ask for that scale."""
        specs = self.tracked_specs()
        base = specs["m16-1243-q1-cpu-look-paired-windowed-s4.json"]
        for name in ("m16-1243-q1-cpu-look-paired-windowed-s16.json", "m16-1243-q1-cpu-look-paired-windowed-s1.json", "m16-1243-q1-cpu-look-paired-windowed-sX.json",
                     "m16-1243-q1-cpu-look-paired-windowed.json", "m16-1243-q1-cpu-look-paired-windowed-s04.json"):
            with self.subTest(name=name):
                mutated = dict(specs)
                mutated[name] = json.loads(json.dumps(base))
                self.assertNotEqual(scale_name_problems(mutated), [], f"{name} holds scale 4 and must be refused")
        right = dict(specs)
        right["m16-1243-q1-cpu-look-paired-windowed-s16.json"] = dict(json.loads(json.dumps(base)), scaleFactor=16)
        self.assertEqual(scale_name_problems(right), [], "an honest two-digit scale name is admitted")

    def test_r7_p8_a2_a_pinned_metric_keeps_its_pinned_json_type_even_when_one_spec_alone_carries_it(self) -> None:
        """Adversary pass 8 A2: partitionLoadApplied appears in ONE spec, so replacing its Boolean true with numeric 1 in every criterion left no second type to
        compare and the evaluator then accepted numeric telemetry 1. METRIC_VALUE_TYPES pins every tracked metric's value type, so the census needs no neighbour."""
        specs = self.tracked_specs()
        seen = {c["metric"] for spec in specs.values() for per in (spec.get("criteria") or {}).values() for crits in per.values() for c in crits}
        self.assertEqual(sorted(seen - set(METRIC_VALUE_TYPES)), [], "a new metric: add its value type to METRIC_VALUE_TYPES")
        for name, metric, value in (("m16-1243-partition-b2-pcore-eload-unpaced-windowed-s1.json", "partitionLoadApplied", 1),
                                    ("m16-1243-partition-b2-pcore-eload-unpaced-windowed-s1.json", "partitionLoadApplied", "true"),
                                    ("m16-1243-speed.json", "cpuFrames", False)):
            with self.subTest(spec=name, metric=metric, value=value):
                mutated = {k: json.loads(json.dumps(v)) for k, v in specs.items()}
                hits = [c for per in mutated[name]["criteria"].values() for crits in per.values() for c in crits if c["metric"] == metric]
                self.assertTrue(hits)
                for criterion in hits:
                    criterion["value"] = value
                self.assertNotEqual(criterion_census_problems(mutated), [], f"{metric} as {value!r} must be refused")
        # a metric carried by one spec respelt everywhere in it (no second spelling to compare) is the pinned metric under another name
        mutated = {k: json.loads(json.dumps(v)) for k, v in specs.items()}
        for criterion in (c for per in mutated["m16-1243-partition-b2-pcore-eload-unpaced-windowed-s1.json"]["criteria"].values() for crits in per.values() for c in crits):
            if criterion["metric"] == "partitionLoadApplied":
                criterion["metric"], criterion["value"] = "PARTITIONLOADAPPLIED", 1
        self.assertNotEqual(criterion_census_problems(mutated), [], "a respelt single-spec metric must be refused")

    @staticmethod
    def criteria_slots(spec: dict):
        """(role, backend, index) of every criterion the spec carries, in both roles and every backend."""
        for role, per_backend in spec["criteria"].items():
            for backend, criteria in per_backend.items():
                for index in range(len(criteria)):
                    yield role, backend, index

    def test_r6_every_criterion_of_every_corpus_spec_has_the_type_the_evaluator_reads(self) -> None:
        """Sweep of the class (sol r5 B1): all criteria in all three files, acceptance and supplementary. lookAssistForced is the real Boolean true (the
        evaluator compares a Boolean criterion type-strictly, so 1, 1.0 or "true" is a different measurement) and lookFlavorReported the string cinematic."""
        seen = set()
        for rel, spec in self.corpus_specs().items():
            for role, backend, index in self.criteria_slots(spec):
                criterion = spec["criteria"][role][backend][index]
                with self.subTest(leg=rel, role=role, backend=backend, metric=criterion["metric"]):
                    seen.add((criterion["metric"], type(criterion["value"]).__name__))
                    self.assertEqual(criterion["op"], "eq")
                    if criterion["metric"] == "lookAssistForced":
                        self.assertIs(criterion["value"], True)
                    else:
                        self.assertEqual(criterion["metric"], "lookFlavorReported")
                        self.assertEqual(criterion["value"], "cinematic")
        self.assertEqual(seen, {("lookAssistForced", "bool"), ("lookFlavorReported", "str")}, "no criterion of another metric or type slipped in")

    def test_r6_a_numeric_or_string_replacement_of_a_boolean_criterion_is_refused_by_the_copy_gate(self) -> None:
        """Sol's literal repro: criteria.acceptance.cpu[0].value = 1 in the M16-1456 spec. Python's == admits 1 and 1.0 for true (the old assertEqual gate);
        typed_json_diff refuses every replacement, in every slot of every corpus file."""
        for rel, original in self.corpus_specs().items():
            for role, backend, index in self.criteria_slots(original):
                if original["criteria"][role][backend][index]["metric"] != "lookAssistForced":
                    continue
                for replacement in (1, 1.0, 0, 0.0, "true", "True", None, False, [True]):
                    with self.subTest(leg=rel, role=role, backend=backend, index=index, replacement=repr(replacement)):
                        mutated = json.loads(json.dumps(original))
                        mutated["criteria"][role][backend][index]["value"] = replacement
                        self.assertIsNotNone(typed_json_diff(mutated, original), "the copy gate admitted the replacement")
                        if replacement in (1, 1.0):
                            self.assertEqual(mutated, original, "why the r1-r5 assertEqual gate admitted it: True == 1 == 1.0 in Python")

    def test_r6_the_evaluator_refuses_numeric_or_string_telemetry_for_the_boolean_criterion(self) -> None:
        """The other half of sol's repro: telemetry {"lookAssistForced": 1, "lookFlavorReported": "cinematic"} must not satisfy a Boolean criterion, in every
        role and backend of every corpus spec; the real Boolean true does."""
        from tools.repo_hygiene.test_la_onoff_ab_leg import judge
        for rel, spec in self.corpus_specs().items():
            for role, per_backend in spec["criteria"].items():
                for backend, criteria in per_backend.items():
                    with self.subTest(leg=rel, role=role, backend=backend):
                        good = judge(criteria, {"lookAssistForced": True, "lookFlavorReported": "cinematic"})
                        self.assertTrue(good["pass"], good)
                        for bad in (1, 1.0, "true", "True", 0):
                            verdict = judge(criteria, {"lookAssistForced": bad, "lookFlavorReported": "cinematic"})
                            self.assertFalse(verdict["pass"], f"lookAssistForced={bad!r} satisfied the Boolean criterion")
                            self.assertTrue(any("lookAssistForced" in f for f in verdict["failures"]), verdict["failures"])

    def test_r6_typed_json_diff_agrees_with_an_exact_oracle_on_generated_documents(self) -> None:
        """Differential check (class: type-blind equality): over every pair of documents built from a pool of scalars that Python's == conflates (true, 1,
        1.0, false, 0, 0.0, "1", null) nested in lists and dicts, typed_json_diff is None exactly when json.dumps(sort_keys=True) -- which spells true, 1 and
        1.0 differently -- is the same string."""
        scalars = [True, False, 1, 0, 1.0, 0.0, -0.0, "1", "true", None, 16, 16.0]
        docs = list(scalars) + [[s] for s in scalars] + [{"value": s} for s in scalars] + [[s, t] for s in scalars[:7] for t in scalars[:7]]
        docs += [{"criteria": {"acceptance": {"cpu": [{"metric": "m", "op": "eq", "value": s}]}}} for s in scalars]
        docs += [{"a": 1, "b": 2}, {"b": 2, "a": 1}, {"a": 1}, [], {}]
        checked = 0
        for a in docs:
            for b in docs:
                with self.subTest(a=repr(a), b=repr(b)):
                    self.assertEqual(typed_json_diff(a, b) is None, json.dumps(a, sort_keys=True) == json.dumps(b, sort_keys=True))
                checked += 1
        self.assertGreater(checked, 5000)

    def test_each_grade_corpus_spec_validates_against_the_leg_schema(self) -> None:
        try:
            import jsonschema
        except ImportError:   # adversary A3: the optional validator absent skips, as the shipped-spec schema suite does
            self.skipTest("jsonschema is not installed")
        schema = json.loads((DV / "leg-spec.schema.json").read_text(encoding="utf-8"))
        for rel in GRADE_CORPUS_LEGS:
            with self.subTest(leg=rel):
                jsonschema.validate(json.loads((DV / rel).read_text(encoding="utf-8")), schema)

    def test_the_lease_batch_preflight_admits_every_grade_corpus_spec(self) -> None:
        cases = {(DV / rel).stem: ((DV / rel).read_text(encoding="utf-8"), "") for rel in GRADE_CORPUS_LEGS}   # r6 (pass 6 A1): the committed TEXT, as production reads it
        rows = run_preflight_probe(self, cases)
        for name in cases:
            with self.subTest(spec=name):
                self.assertEqual(rows[name][0], "", rows[name][1])


if __name__ == "__main__":
    unittest.main()
