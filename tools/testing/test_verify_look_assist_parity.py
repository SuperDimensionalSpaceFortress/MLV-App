"""Failure cases for the GUI versus batch playback check."""
import hashlib
import json
import unittest
from pathlib import Path
from unittest.mock import Mock
import io
from verify_look_assist_parity import verify


class LookAssistParityTest(unittest.TestCase):
    def setUp(self):
        controls = dict(exposure=292, temperature=5970, tint=16, pivot=46, contrast=14,
                        shadows=32, highlights=-34, vibrance=3, raw_black=20470,
                        raw_white=5525, chroma_smooth=1, analysis_frame=0, scene="shade",
                        fallback=False, curve="0:293:5840:8;60:294:5680:6")
        self.gui = {"look_assist_" + k: v for k, v in controls.items()}
        self.gui.update(input_clip="C:/Day/sample.MLV", look_assist_enabled=True,
                        look_assist_diagnostics_valid=True, look_assist_settle_smoke_ran=True,
                        look_assist_settle_smoke_stable=True, look_assist_receipt_xml=(
                            "<receipt><exposure>292</exposure><temperature>5970</temperature>"
                            "<tint>16</tint><contrast>14</contrast><pivot>46</pivot>"
                            "<shadows>32</shadows><highlights>-34</highlights><vibrance>3</vibrance>"
                            "<rawBlack>20470</rawBlack><rawWhite>5525</rawWhite>"
                            "<chromaSmooth>1</chromaSmooth></receipt>"))
        self.log = ("[BATCH] LOOK_ASSIST controls " + json.dumps(dict(controls, input_clip=self.gui["input_clip"], run_id="a"*32))
                    + "\n[BATCH] RENDER_VERIFIED sample decoded_frames=120"
                    + "\n[BATCH] LOOK_ASSIST render " + json.dumps(dict(
                        run_id="a"*32, input_clip=self.gui["input_clip"], output="C:/out/sample.mp4",
                        sha256=hashlib.sha256(b"video").hexdigest(), decoded_frames=120)))
        digest = hashlib.sha256(self.gui["look_assist_receipt_xml"].encode()).hexdigest()
        self.report = {"hasSignal": True, "sameGeometry": True, "width": 2, "height": 2,
                       "receiptSha256": digest, "clip": self.gui["input_clip"], "frame": 0, "pass": True, "samples": 12,
                       "gradeFingerprintsMatch": True, "mismatchedSamples": 0, "maxAbsDiff": 0}

    def test_batch_must_be_for_one_matching_input_and_positive_decode(self):
        for log in (self.log.replace("C:/Day/", "C:/Night/"),
                    self.log.replace("=120", "=0"), self.log.replace("=120", "=12bad"),
                    self.log.replace("[BATCH]", "prefix [BATCH]"),
                    self.log + "\n[BATCH] RENDER_VERIFIED sample decoded_frames=3"):
            with self.subTest(log=log), self.assertRaises(ValueError):
                verify(self.gui, log, [self.report])

    def test_reject_impossible_and_mistyped_reports(self):
        for field, value in (("hasSignal", False), ("sameGeometry", False), ("width", True),
                             ("height", 3), ("samples", 9), ("frame", -1), ("frame", 120), ("frame", None), ("frame", "0"),
                             ("frame", False), ("samples", True), ("samples", 1.5), ("samples", 1e308),
                             ("pass", "false"), ("gradeFingerprintsMatch", "false"),
                             ("maxAbsDiff", False), ("mismatchedSamples", 0.0)):
            with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                verify(self.gui, self.log, [{**self.report, field: value}])

    def test_wrong_render_run_or_output_is_rejected(self):
        start, end = self.log.split("\n[BATCH] LOOK_ASSIST render ")
        for change in (dict(run_id="b"*32), dict(input_clip="C:/Night/sample.MLV"),
                       dict(sha256=""), dict(output=""), dict(decoded_frames=119)):
            bad = start + "\n[BATCH] LOOK_ASSIST render " + json.dumps({**json.loads(end), **change})
            with self.subTest(change=change), self.assertRaises(ValueError):
                verify(self.gui, bad, [self.report])

    def test_render_file_matches_export_digest(self):
        path = Mock(spec=Path)
        path.open.side_effect = [io.BytesIO(b"video"), io.BytesIO(b"other")]
        verify(self.gui, self.log, [self.report], path)
        with self.assertRaises(ValueError):
            verify(self.gui, self.log, [self.report], path)

    def test_matching_controls_and_frame(self):
        self.assertEqual(verify(self.gui, self.log, [self.report])["samples"], 12)

    def test_prior_gui_wb_frame_and_dynamic_drift_are_detected(self):
        for key, value in (("temperature", 5780), ("tint", 10), ("analysis_frame", 160),
                           ("curve", ""), ("raw_white", 6000), ("settle_smoke_stable", False)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                verify({**self.gui, "look_assist_" + key: value}, self.log, [self.report])

    def test_wrong_frame_evidence_and_stale_receipts_are_rejected(self):
        for changed in ({"receiptSha256": "0" * 64}, {"clip": "other.MLV"}, {"mismatchedSamples": 1},
                        {"gradeFingerprintsMatch": False}, {"samples": 0}):
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                verify(self.gui, self.log, [{**self.report, **changed}])
        with self.assertRaises(ValueError):
            verify(self.gui, self.log, [])
        self.gui["look_assist_receipt_xml"] = self.gui["look_assist_receipt_xml"].replace("5970", "5780")
        with self.assertRaises(ValueError):
            verify(self.gui, self.log, [self.report])
