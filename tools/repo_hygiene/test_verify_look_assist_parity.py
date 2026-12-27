"""Failure cases for the GUI versus batch playback check."""
import hashlib
import json
import unittest
from pathlib import Path
from unittest.mock import Mock
import io
from tools.testing.verify_look_assist_parity import verify


class LookAssistParityTest(unittest.TestCase):
    @staticmethod
    def capture(gui, body, dest=None):
        source = gui["input_clip"]
        stem = source.rsplit("/", 1)[-1].rsplit(".", 1)[0]
        if dest is None:
            dest = "C:/out/" + stem + ".mp4"
        return (f"[BATCH] START input={source} output={dest} export-format=rendered-video "
                "rendered-codec=h264 rendered-container=mp4 ffmpeg=/bin/ffmpeg\n"
                f"[BATCH] FILE {stem} frames=150\n" + body
                + f"\n[BATCH] DONE {stem} exported=120 skipped=0 elapsed=2.5\n"
                + "[BATCH] COMPLETE files=1 succeeded=1 failed=0 total_elapsed=2.5\n")

    def test_requires_exactly_one_complete_success(self):
        log = self.capture(self.gui, self.log)
        self.check_export(self.gui, log, [self.report], complete=True)
        for bad in (log.split("[BATCH] DONE")[0], log.split("[BATCH] COMPLETE")[0],
                    log.replace("exported=120", "exported=119"), log.replace("skipped=0", "skipped=1"),
                    log.replace("files=1 succeeded=1 failed=0", "files=2 succeeded=1 failed=1"),
                    log.replace("FILE sample frames=150", "FILE sample frames=99"),
                    log.replace("input=C:/Day/sample.MLV", "input=C:/Night/sample.MLV"),
                    log.replace("output=C:/out/sample.mp4", "output=elsewhere.mp4"),
                    log.replace("rendered-codec=h264", "rendered-codec=h265"),
                    log.replace("rendered-container=mp4", "rendered-container=mov"),
                    log + "[BATCH] FAIL other error=rendered export exit 3 exported=0 skipped=0 elapsed=0.1\n",
                    log + "[BATCH] COMPLETE files=1 succeeded=1 failed=0 total_elapsed=2.5\n",
                    log.split("[BATCH] COMPLETE")[0] + "[BATCH] START input=b output=c\n"
                    "[BATCH] FAIL b error=rendered export exit 3 exported=0 skipped=0 elapsed=0.1\n"
                    "[BATCH] COMPLETE files=2 succeeded=1 failed=1 total_elapsed=2.6\n"):
            with self.subTest(tail=bad[-70:]), self.assertRaises(ValueError):
                self.check_export(self.gui, bad, [self.report], complete=True)

    def test_multiline_destination_in_outer_start(self):
        gui = dict(self.gui, input_clip="/tmp/sample.MLV")
        report = dict(self.report, clip=gui["input_clip"])
        for marker in ("RENDER_START", "COMPLETE", "FAIL", "LOOK_ASSIST render", " output=/alternate"):
            dest = "/tmp/out\n[BATCH] " + marker + " archive/sample.mp4"
            controls, start, verified, export = self.log.replace("C:/Day/", "/tmp/").split("\n")
            start = start.replace("C:/out/sample.mp4", dest)
            record = json.loads(export.split(" render ", 1)[1])
            record.update(start_record=start, output=dest)
            body = "\n".join([controls, start, verified, "[BATCH] LOOK_ASSIST render " + json.dumps(record)])
            self.check_export(gui, self.capture(gui, body, dest), [report], complete=True)

    @staticmethod
    def check_export(gui, log, reports, rendered_file=None, complete=False):
        if rendered_file is None:
            rendered_file = Mock(spec=Path)
            rendered_file.open.return_value = io.BytesIO(b"video")
        if not complete:
            log = LookAssistParityTest.capture(gui, log)
        return verify(gui, log, reports, rendered_file)

    def test_needs_rendered_bytes(self):
        with self.assertRaises((ValueError, TypeError)):
            verify(self.gui, self.log, [self.report])
        with self.assertRaises(ValueError):
            verify(self.gui, self.log, [self.report], None)

    def test_namespaced_or_nested_shadow_fields_are_refused(self):
        for tag in ('<ext:exposure xmlns:ext="urn:look-test">291</ext:exposure>',
                    '<nested><exposure>291</exposure></nested>'):
            xml = self.gui["look_assist_receipt_xml"].replace("</receipt>", tag + "</receipt>")
            report = dict(self.report, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())
            with self.subTest(tag=tag), self.assertRaises(ValueError):
                self.check_export(dict(self.gui, look_assist_receipt_xml=xml), self.log, [report])

    def test_preserve_source_path_case(self):
        other = self.gui["input_clip"].replace("Day", "day")
        with self.assertRaises(ValueError):
            self.check_export(self.gui, self.log.replace("Day/", "day/"), [self.report])
        with self.assertRaises(ValueError):
            self.check_export(self.gui, self.log, [dict(self.report, clip=other)])

    def setUp(self):
        self.raw = ("fix=1 iso=1 valid=2 pattern=-4 correction=-1 ev=-4 delta=15 interp=0 chroma=1 "
                    "black=2047 white=5525 mean23=0 debayer=1 alias=0 blend=1 avg=0 disableAlias=0")
        controls = dict(exposure=292, temperature=5970, tint=16, pivot=46, contrast=14,
                        shadows=32, highlights=-34, vibrance=3, raw_black=20470,
                        raw_white=5525, chroma_smooth=1, analysis_frame=0, scene="shade",
                        fallback=False, dynamic_enabled=True, source_sha256="b"*64, gradation="0;0;1;1;?"*4, curve="0:293:5840:8;60:294:5680:6")
        self.gui = {"look_assist_" + k: v for k, v in controls.items()}
        self.gui.update(input_clip="C:/Day/sample.MLV", look_assist_enabled=True,
                        look_assist_diagnostics_valid=True, look_assist_settle_smoke_ran=True,
                        look_assist_settle_smoke_stable=True, look_assist_receipt_xml=(
                            '<receipt version="4"><stretchFactorX>1</stretchFactorX><stretchFactorY>1</stretchFactorY><lookAssistEnabled>1</lookAssistEnabled><cutIn>1</cutIn><cutOut>120</cutOut>'+"<exposure>292</exposure><temperature>5970</temperature>"
                            "<tint>16</tint><contrast>14</contrast><pivot>46</pivot>"
                            "<shadows>32</shadows><highlights>-34</highlights><vibrance>3</vibrance>"
                            "<rawBlack>20470</rawBlack><rawWhite>5525</rawWhite>"
                            "<chromaSmooth>1</chromaSmooth><lookAssistDynamic>1</lookAssistDynamic>"
                            "<gradationCurve>" + controls["gradation"] + "</gradationCurve>"
                            "<lookAssistKeyframes>" + controls["curve"] + "</lookAssistKeyframes></receipt>"))
        start = "[BATCH] RENDER_START sample codec=h264 container=mp4 source=2x2 output=2x2 scaled=false fps=24 frames=120 cutIn=1 cutOut=120 out=C:/out/sample.mp4"
        verified = ("[BATCH] RENDER_VERIFIED sample decoded_frames=120 decoded_duration=5.0"
                    " decoded_frame_bytes=12 dimensions=2x2 bytes=5 container_probe=C:/video tools/ffprobe.exe"
                    " probe_source=ffprobe-json codec=h264 container=mp4 sar=unset dar=unset")
        self.grade = ("[BATCH] GRADE exposure=4.1200 contrast=0.0910 pivot=0.4600 kelvin=5970.0 tint=0.40 "
                      "clarity=0.0000 vibrance=1.0561 saturation=1.0000 shadows=0.4800 highlights=-0.5100 "
                      "sharpen=0.0000 camMatrix=1 gamut=0 tonemap=1 gamma=3.1500 lut=0 filter=0 vignette=0 "
                      "exr=1 agx=1 transfer=(x < 0.0) ? 0 : pow(x / (1.0 + x), 1/3.15)")
        self.log = ("[BATCH] LOOK_ASSIST controls " + json.dumps(dict(controls, input_clip=self.gui["input_clip"], run_id="a"*32))
                    + "\n" + start + "\n" + verified
                    + "\n[BATCH] LOOK_ASSIST render " + json.dumps(dict(
                        stretch_x=1, stretch_y=1, resize_width=0, resize_height=0,
                        start_record=start, verified_record=verified,
                        run_id="a"*32, input_clip=self.gui["input_clip"], output="C:/out/sample.mp4",
                        source_sha256="b"*64, gradation_sha256="c"*64, dynamic_active=True, grade=self.grade, raw_frames=[self.raw]*120,
                        rgb_sha256=["d"*64]*120,
                        sha256=hashlib.sha256(b"video").hexdigest(), decoded_frames=120, first_frame=0, last_frame=119)))
        digest = hashlib.sha256(self.gui["look_assist_receipt_xml"].encode()).hexdigest()
        self.report = {"schema": "mlvapp.receipt-parity/1", "guiGrade": self.grade, "headlessGrade": self.grade,
                       "dynamicExport": True, "exportRgbSha256": "d"*64,
                       "guiRawBefore": self.raw, "headlessRawBefore": self.raw,
                       "guiRaw": self.raw, "headlessRaw": self.raw, "headlessUnsupported": "",
                       "guiDecoded": True, "headlessDecoded": True, "hasSignal": True, "sameGeometry": True, "width": 2, "height": 2,
                       "sourceSha256": "b"*64, "headlessSourceSha256": "b"*64,
                       "guiGradationSha256": "c"*64, "headlessGradationSha256": "c"*64,
                       "receiptSha256": digest, "clip": self.gui["input_clip"], "frame": 0, "pass": True, "samples": 12,
                       "gradeFingerprintsMatch": True, "mismatchedSamples": 0, "maxAbsDiff": 0}

    def test_batch_must_be_for_one_matching_input_and_positive_decode(self):
        for log in (self.log.replace("C:/Day/", "C:/Night/"),
                    self.log.replace("=120", "=0"), self.log.replace("=120", "=12bad"),
                    self.log.replace("[BATCH]", "prefix [BATCH]"),
                    self.log + "\n[BATCH] RENDER_VERIFIED sample decoded_frames=3"):
            with self.subTest(log=log), self.assertRaises(ValueError):
                self.check_export(self.gui, log, [self.report])

    def test_reject_impossible_and_mistyped_reports(self):
        for field, value in (("hasSignal", False), ("sameGeometry", False), ("width", True),
                             ("height", 3), ("samples", 9), ("frame", -1), ("frame", 120), ("frame", None), ("frame", "0"),
                             ("frame", False), ("samples", True), ("samples", 1.5), ("samples", 1e308),
                             ("pass", "false"), ("gradeFingerprintsMatch", "false"),
                             ("maxAbsDiff", False), ("mismatchedSamples", 0.0)):
            with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                self.check_export(self.gui, self.log, [{**self.report, field: value}])

    def test_wrong_render_run_or_output_is_rejected(self):
        start, end = self.log.split("\n[BATCH] LOOK_ASSIST render ")
        for change in (dict(run_id="b"*32), dict(input_clip="C:/Night/sample.MLV"),
                       dict(sha256=""), dict(output=True), dict(output=""), dict(decoded_frames=119)):
            bad = start + "\n[BATCH] LOOK_ASSIST render " + json.dumps({**json.loads(end), **change})
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.check_export(self.gui, bad, [self.report])

    def test_render_file_matches_export_digest(self):
        path = Mock(spec=Path)
        path.open.side_effect = [io.BytesIO(b"video"), io.BytesIO(b"other")]
        self.check_export(self.gui, self.log, [self.report], path)
        with self.assertRaises(ValueError):
            self.check_export(self.gui, self.log, [self.report], path)

    def test_reject_contradictory_fields(self):
        for change in (dict(schema="other"), dict(headlessUnsupported="missing"),
                       dict(headlessGrade="other"), dict(guiRaw="other"), dict(guiDecoded=False)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.check_export(self.gui, self.log, [{**self.report, **change}])
        for key, value in (("analysis_frame", -1), ("scene", []), ("fallback", "false")):
            log = self.log.replace(json.dumps({key:self.gui["look_assist_"+key]})[1:-1],
                                   json.dumps({key:value})[1:-1])
            with self.subTest(key=key), self.assertRaises(ValueError):
                self.check_export({**self.gui, "look_assist_"+key:value}, log, [self.report])

    def test_trimmed_render_cannot_credit_source_frame_zero(self):
        log = self.log.replace('"first_frame": 0', '"first_frame": 120').replace('"last_frame": 119', '"last_frame": 239')
        with self.assertRaises(ValueError):
            self.check_export(self.gui, log, [self.report])

    def test_duplicate_slider_or_wrong_dynamic_curve_with_matching_hash(self):
        for tag in ("<exposure>0</exposure>", "<lookAssistKeyframes>0:0:6000:0</lookAssistKeyframes>"):
            xml = self.gui["look_assist_receipt_xml"].replace("</receipt>", tag+"</receipt>")
            report = dict(self.report, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())
            with self.subTest(tag=tag), self.assertRaises(ValueError):
                self.check_export(dict(self.gui, look_assist_receipt_xml=xml), self.log, [report])

    def test_omitted_empty_keyframes_round_trip(self):
        curve = self.gui["look_assist_curve"]
        tag = "<lookAssistKeyframes>" + curve + "</lookAssistKeyframes>"
        xml = self.gui["look_assist_receipt_xml"].replace(tag, "")
        report = dict(self.report, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())
        gui = dict(self.gui, look_assist_receipt_xml=xml)
        with self.assertRaises(ValueError):
            self.check_export(gui, self.log, [report])
        gui["look_assist_curve"] = ""
        log = self.log.replace(curve, "").replace('"dynamic_active": true', '"dynamic_active": false')
        report["dynamicExport"] = False
        self.assertEqual(self.check_export(gui, log, [report])["samples"], 12)
        for invalid in ("<lookAssistKeyframes>0:0:6000:0</lookAssistKeyframes>",
                        "<lookAssistKeyframes/><lookAssistKeyframes/>"):
            changed = xml.replace("</receipt>", invalid+"</receipt>")
            digest = hashlib.sha256(changed.encode()).hexdigest()
            with self.subTest(tag=invalid), self.assertRaises(ValueError):
                self.check_export(dict(gui, look_assist_receipt_xml=changed), log, [dict(report, receiptSha256=digest)])

    def test_source_bytes_and_installed_gradation_must_match(self):
        for field in ("sourceSha256", "headlessSourceSha256", "guiGradationSha256", "headlessGradationSha256"):
            with self.subTest(field=field), self.assertRaises(ValueError):
                self.check_export(self.gui, self.log, [{**self.report, field: "f"*64}])
        for old in ("b"*64, "c"*64):
            with self.assertRaises(ValueError):
                self.check_export(self.gui, self.log.replace(old, "a"*64), [self.report])
        xml = self.gui["look_assist_receipt_xml"].replace("0;0;1;1;?", "0;0;0.5;0.2;1;1;?", 1)
        with self.assertRaises(ValueError):
            self.check_export(dict(self.gui, look_assist_receipt_xml=xml), self.log,
                   [dict(self.report, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())])

    def test_start_record_must_confirm_the_same_interval(self):
        for log in (self.log.replace("cutIn=1 cutOut=120", "cutIn=121 cutOut=240"),
                    self.log.replace("frames=120 cutIn", "frames=100 cutIn"),
                    self.log.replace("RENDER_START", "MISSING_START"),
                    self.log + "\n[BATCH] RENDER_START sample codec=h264 frames=120 cutIn=1 cutOut=120 out=test"):
            with self.subTest(log=log), self.assertRaises(ValueError):
                self.check_export(self.gui, log, [self.report])

    def test_gradation_identity_resets(self):
        for reset in ("", "0.5;0.5;", "0.5;"):
            curve = "0;0;1;1;?" + reset + "?" + "0;0;1;1;?"*2
            xml = self.gui["look_assist_receipt_xml"].replace("0;0;1;1;?"*4, curve)
            gui = dict(self.gui, look_assist_receipt_xml=xml)
            log = self.log.replace("0;0;1;1;?"*4, curve)
            report = dict(self.report, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())
            if reset == "0.5;":
                with self.assertRaises(ValueError):
                    self.check_export(gui, log, [report])
            else:
                self.check_export(gui, log, [report])

    def test_framed_paths_cannot_add_or_hide_events(self):
        marker = "[BATCH] LOOK_ASSIST multiline "

        def framed(record):
            return marker + json.dumps([record])

        path = "/tmp/file\n[BATCH] DONE archive/tool"
        capture = self.capture(self.gui, self.log)
        start, rest = capture.split("\n", 1)
        start = start.replace("/bin/ffmpeg", path)
        lines = [framed("[BATCH] RECEIPT source=explicit path=" + path),
                 framed(start), framed("[BATCH] RENDER_COMMAND " + path + " " + path), rest]
        log = "\n".join(lines)
        self.check_export(self.gui, log, [self.report], complete=True)
        for extra in (framed("[BATCH] DONE " + path), framed("[BATCH] FAIL " + path),
                      marker + "[]", marker + '["bad","record"]', marker + "null"):
            with self.subTest(extra=extra), self.assertRaises(ValueError):
                self.check_export(self.gui, extra + "\n" + log, [self.report], complete=True)

    def test_native_frame_and_dimension_limits(self):
        log = self.capture(self.gui, self.log)
        for bad in (log.replace("frames=150", "frames=2147483648"),
                    log.replace("frames=150", "frames=4294967297"),
                    log.replace("2x2", "4294967296x2").replace("frame_bytes=12", "frame_bytes=25769803776")):
            with self.subTest(), self.assertRaises(ValueError):
                report = dict(self.report, width=4294967296, samples=25769803776) if "4294967296x" in bad else self.report
                self.check_export(self.gui, bad, [report], complete=True)

    def test_multiline_ffmpeg_in_outer_start(self):
        gui = dict(self.gui, input_clip="/tmp/sample.MLV")
        report = dict(self.report, clip=gui["input_clip"])
        for marker in ("\n[BATCH] RENDER_VERIFIED ", "\r\n[BATCH] FILE ", " output="):
            path = "/private/tool" + marker + "archive/ffmpeg"
            body, export = self.log.replace("C:/Day/", "/tmp/").rsplit(" render ", 1)
            record = dict(json.loads(export), ffmpeg_executable=path)
            log = self.capture(gui, body + " render " + json.dumps(record))
            self.check_export(gui, log.replace("ffmpeg=/bin/ffmpeg", "ffmpeg=" + path), [report], complete=True)
            with self.assertRaises(ValueError):
                self.check_export(gui, log, [report], complete=True)

    def test_measured_aspect_matches_decoded_dimensions(self):
        log = self.log.replace("sar=unset dar=unset", "sar=1:1 dar=2:2")
        self.check_export(self.gui, log, [self.report])
        for ratio in ("3:2", "0:0", "1:0", "invalid"):
            with self.subTest(ratio=ratio), self.assertRaises(ValueError):
                self.check_export(self.gui, log.replace("dar=2:2", "dar=" + ratio), [self.report])

    def test_qt_accepts_whitespace_around_curve_numbers(self):
        log = self.log.replace("0;0;1;1;?", " 0 ; 0 ; 1 ; 1 ;?")
        self.check_export(self.gui, log, [self.report])
        with self.assertRaises(ValueError):
            self.check_export(self.gui, log.replace(" 0 ", "  ", 1), [self.report])

    def test_same_gradation_at_renderer_precision(self):
        xml = self.gui["look_assist_receipt_xml"].replace("0;0;1;1;?", "0;0;0.5;0.5;1;1;?")
        log = self.log.replace("0;0;1;1;?", "0;0;0.500000001;0.5;1;1;?")
        report = dict(self.report, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())
        gui = dict(self.gui, look_assist_receipt_xml=xml)
        self.assertEqual(self.check_export(gui, log, [report])["samples"], 12)
        for changed in ("0.500001", "1e999", "1e39", "1e-99"):
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                self.check_export(gui, log.replace("0.500000001", changed, 1), [report])

    def test_same_gradation_with_qt_exponent_padding(self):
        xml = self.gui["look_assist_receipt_xml"].replace("0;0;1;1;?", "1e-05;1e-05;1;1;?")
        log = self.log.replace("0;0;1;1;?", "1e-5;1e-5;1;1;?")
        report = dict(self.report, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())
        gui = dict(self.gui, look_assist_receipt_xml=xml)
        self.assertEqual(self.check_export(gui, log, [report])["samples"], 12)
        for changed in ("1e-4", "NaN", "Infinity", "", "1.1e-5"):
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                self.check_export(gui, log.replace("1e-5", changed, 1), [report])

    def test_curve_must_be_enabled_and_active(self):
        for field in ("dynamic_enabled", "dynamic_active"):
            with self.subTest(field=field), self.assertRaises(ValueError):
                self.check_export(self.gui, self.log.replace('"'+field+'": true', '"'+field+'": false'), [self.report])

    def test_output_and_cap_must_describe_this_render(self):
        for bad in (self.log.replace("out=C:/out/sample.mp4", "out=C:/out/other.mp4"),
                    self.log.replace("out=C:/out/sample.mp4", "out="),
                    "[BATCH] MAX_FRAMES other max=120 cutIn=1 cutOut=120 originalCutOut=150\n"+self.log):
            with self.subTest(log=bad), self.assertRaises(ValueError):
                self.check_export(self.gui, bad, [self.report])

    def test_unicode_separators_inside_a_clip_name_are_not_records(self):
        for name in ("sample\u2028take", "sample\u0085take"):
            prefix = "C:/Day/"+name+".MLV"
            log = self.log.replace("sample", name)
            with self.subTest(name=name):
                self.assertEqual(self.check_export(dict(self.gui, input_clip=prefix), log,
                    [dict(self.report, clip=prefix)])["samples"], 12)

    def test_matching_fingerprints_cannot_hide_wrong_applied_sliders(self):
        self.check_export(self.gui, self.log, [self.report])
        for old, new in (("4.1200", "1.2000"), ("0.0910", "0.1400"), ("0.4600", "0.7500"),
                         ("5970.0", "6000.0"), ("0.40 ", "1.60 "), ("1.0561", "1.0000"),
                         ("0.4800", "0.4900"), ("-0.5100", "0.5100"), ("4.1200", "nan"),
                         ("4.1200", "4.1200 exposure=1.2000"), (self.grade, "grade")):
            wrong = self.grade.replace(old, new)
            self.assertNotEqual(self.grade, wrong)
            report = dict(self.report, guiGrade=wrong, headlessGrade=wrong)
            with self.subTest(old=old), self.assertRaises(ValueError):
                self.check_export(self.gui, self.log.replace(self.grade, wrong), [report])

    def test_other_run_or_grade_cannot_certify_frames(self):
        for field in ("Grade", "Raw"):
            report = dict(self.report, **{"gui"+field: "other", "headless"+field: "other"})
            with self.assertRaises(ValueError):
                self.check_export(self.gui, self.log, [report])
        for change in ("cutOut=120", "decoded_frames=120"):
            with self.assertRaises(ValueError):
                self.check_export(self.gui, self.log.replace(change, change+" run_id=b", 1), [self.report])
        with self.assertRaises(ValueError):
            self.check_export(self.gui, self.log.replace('"decoded_frames": 120', '"decoded_frames":119,"decoded_frames":120'), [self.report])

    def test_receipt_version_and_unique_fields_are_required(self):
        original = self.gui["look_assist_receipt_xml"]
        for xml in (original.replace('version="4"', 'other="0" version="4"'),
                    original.replace("</receipt>", "<saturation>0</saturation><saturation>1</saturation></receipt>")):
            report = dict(self.report, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())
            with self.assertRaises(ValueError):
                self.check_export(dict(self.gui, look_assist_receipt_xml=xml), self.log, [report])

    def test_cap_fields_inside_a_filename(self):
        name = "sample cutIn=2 cutOut=3 take"
        prefix = "C:/Day/"+name+".MLV"
        cap = "[BATCH] MAX_FRAMES "+name+" max=120 cutIn=1 cutOut=120 originalCutOut=150\n"
        xml = self.gui["look_assist_receipt_xml"].replace("<cutOut>120", "<cutOut>150")
        gui = dict(self.gui, input_clip=prefix, look_assist_receipt_xml=xml)
        report = dict(self.report, clip=prefix, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())
        log = self.log.replace("sample", name)
        self.check_export(gui, cap+log, [report])
        with self.assertRaises(ValueError):
            self.check_export(gui, cap.replace("originalCutOut=150", "originalCutOut=151")+log, [report])

    def test_raw_flag_domains_apply_to_every_frame(self):
        prefix, end = self.log.split("\n[BATCH] LOOK_ASSIST render ")
        export = json.loads(end)
        for old, new in (("fix=1", "fix=2147483647"), ("fix=1", "fix=-1"),
                         ("iso=1", "iso=3"), ("mean23=0", "mean23=2"),
                         ("disableAlias=0", "disableAlias=-1"), ("avg=0", "avg=1"),
                         ("debayer=1", "debayer=9"), ("valid=2", "valid=-2"),
                         ("black=2047", "black=6000"),
                         ("black=2047", "black=2048"), ("white=5525", "white=5526"),
                         ("chroma=1", "chroma=0")):
            bad = self.raw.replace(old, new)
            export["raw_frames"][1] = bad
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                self.check_export(self.gui, prefix + "\n[BATCH] LOOK_ASSIST render " + json.dumps(export), [self.report])
            report = dict(self.report, guiRaw=bad, headlessRaw=bad)
            with self.subTest(sampled=bad), self.assertRaises(ValueError):
                self.check_export(self.gui, self.log.replace(self.raw, bad), [report])

    def test_unsampled_raw_must_be_a_native_record(self):
        prefix, end = self.log.split("\n[BATCH] LOOK_ASSIST render ")
        export = json.loads(end)
        for bad in ("garbage", self.raw.replace("ev=-4", "ev=nan"), self.raw[:-1], self.raw + " extra"):
            export["raw_frames"][1] = bad
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                self.check_export(self.gui, prefix + "\n[BATCH] LOOK_ASSIST render " + json.dumps(export), [self.report])

    def test_black_tenths_follow_native_integer_truncation(self):
        from tools.testing.verify_look_assist_parity import valid_calibration
        controls = dict(raw_black=20479, raw_white=5525, chroma_smooth=1)
        self.assertTrue(valid_calibration(self.raw, controls))
        self.assertFalse(valid_calibration(self.raw.replace("black=2047", "black=2048"), controls))

    def test_calibration_is_compared_after_the_corresponding_decode(self):
        prefix, end = self.log.split("\n[BATCH] LOOK_ASSIST render ")
        export = json.loads(end)

        def with_raw(states):
            return prefix + "\n[BATCH] LOOK_ASSIST render " + json.dumps(dict(export, raw_frames=states))

        changed = self.raw.replace("ev=-4", "ev=-3.5")
        states = [self.raw] * 119 + [changed]
        frame = dict(self.report, frame=119)
        for rows in (states, states[:-1], None, [""] * 120):
            with self.subTest(rows=type(rows)), self.assertRaises(ValueError):
                self.check_export(self.gui, with_raw(rows), [frame])
        self.check_export(self.gui, with_raw(states),
                          [self.report, dict(frame, guiRaw=changed, headlessRaw=changed)])
        with self.assertRaises(ValueError):
            self.check_export(self.gui, self.log, [dict(self.report, guiRawBefore="manual")])

    def test_receipt_and_batch_must_have_native_keyframes(self):
        old = self.gui["look_assist_curve"]
        for curve in ("bad;bad", old+";", "0:401:6000:0;1:0:6000:0",
                      "0:-401:6000:0", "0:0:10001:0", "0:0:1999:0", "0:0:6000:-101",
                      "2147483648:0:6000:0", "1:0:6000:0;0:0:6000:0", "0:0:6000:0;0:0:6000:0",
                      "0:0.1:6000:0", "01:0:6000:0", "0:+1:6000:0",
                      ";".join(f"{i}:0:6000:0" for i in range(257))):
            xml = self.gui["look_assist_receipt_xml"].replace(old, curve)
            gui = dict(self.gui, look_assist_receipt_xml=xml, look_assist_curve=curve)
            report = dict(self.report, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())
            log = self.log.replace(old, curve)
            if ";" not in curve:
                log = log.replace('"dynamic_active": true', '"dynamic_active": false')
            with self.subTest(curve=curve[:40]), self.assertRaises(ValueError):
                self.check_export(gui, log, [report])

    def test_source_must_be_absolute_even_when_all_records_agree(self):
        for root in ("relative/", "C:relative/", "../"):
            name = self.gui["input_clip"].replace("C:/Day/", root)
            with self.subTest(root=root), self.assertRaises(ValueError):
                self.check_export(dict(self.gui, input_clip=name), self.log.replace("C:/Day/", root),
                                  [dict(self.report, clip=name)])

    def test_render_rows_must_be_bound_to_the_export(self):
        for original in ("codec=h264", "decoded_frames=120"):
            with self.assertRaises(ValueError):
                self.check_export(self.gui, self.log.replace(original, original+" unexpected=true", 1), [self.report])

    def test_verification_consumes_reports_once(self):
        with self.assertRaises(ValueError):
            self.check_export(self.gui, self.log, iter(()))
        result = self.check_export(self.gui, self.log, iter([self.report]))
        self.assertEqual(result["samples"], 12)

    def test_applied_pixels_and_dynamic_state_must_match(self):
        for change in (dict(exportRgbSha256="e"*64), dict(dynamicExport=False)):
            with self.assertRaises(ValueError):
                self.check_export(self.gui, self.log, [dict(self.report, **change)])
        with self.assertRaises(ValueError):
            self.check_export(dict(self.gui, look_assist_fallback=True),
                              self.log.replace('"fallback": false', '"fallback": true'), [self.report])

    def test_conflicting_fields_in_both_record_copies(self):
        for old, new in ((" frames=120", " frames=119 frames=120"),
                         ("decoded_frames=120", "decoded_frames=120 decoded_frames=119"),
                         ("decoded_frames=120", "decoded_frames=120 run_id=ignored")):
            with self.subTest(new=new), self.assertRaises(ValueError):
                self.check_export(self.gui, self.log.replace(old, new), [self.report])

    def test_posix_backslash_is_part_of_name(self):
        path = "/tmp/review/take\\A.MLV"
        log = self.log.replace("C:/Day/", "/tmp/review/")
        prefix, end = log.split("\n[BATCH] LOOK_ASSIST render ")
        controls, start, verified = prefix.split("\n")
        controls = controls.replace("sample", "take\\\\A")
        start, verified = (row.replace("sample", "take\\A") for row in (start, verified))
        log = "\n".join([controls, start, verified, "[BATCH] LOOK_ASSIST render " + end.replace("sample", "take\\\\A")])
        gui = dict(self.gui, input_clip=path)
        self.check_export(gui, log, [dict(self.report, clip=path)])
        with self.assertRaises(ValueError):
            self.check_export(gui, log, [dict(self.report, clip=path.replace("\\", "/"))])

    def test_static_receipt_omits_dynamic_tags(self):
        curve = self.gui["look_assist_curve"]
        xml = self.gui["look_assist_receipt_xml"].replace("<lookAssistDynamic>1</lookAssistDynamic>", "")
        xml = xml.replace("<lookAssistKeyframes>"+curve+"</lookAssistKeyframes>", "")
        log = self.log.replace(curve, "").replace('"dynamic_active": true', '"dynamic_active": false')
        log = log.replace('"dynamic_enabled": true', '"dynamic_enabled": false')
        gui = dict(self.gui, look_assist_curve="", look_assist_receipt_xml=xml)
        report = dict(self.report, dynamicExport=False, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())
        self.assertEqual(self.check_export(gui, log, [report])["samples"], 12)

    def test_enabled_flag_required_in_receipt(self):
        for value in ("0", "true", ""):
            xml = self.gui["look_assist_receipt_xml"].replace("<lookAssistEnabled>1</lookAssistEnabled>",
                        "<lookAssistEnabled>"+value+"</lookAssistEnabled>" if value else "")
            with self.subTest(value=value), self.assertRaises(ValueError):
                self.check_export(dict(self.gui, look_assist_receipt_xml=xml), self.log,
                        [dict(self.report, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())])

    def test_compare_geometry_and_verified_byte_counts(self):
        for old, new in (("bytes=5 ", "bytes=0 "), ("bytes=5 ", "bytes=6 "),
                         ("decoded_frame_bytes=12", "decoded_frame_bytes=13"),
                         ("dimensions=2x2", "dimensions=4x4"), ("output=2x2", "output=4x4"),
                         ("source=2x2", "source=4x4"),
                         ("decoded_duration=5.0", "decoded_duration=0.0")):
            with self.subTest(new=new), self.assertRaises(ValueError):
                self.check_export(self.gui, self.log.replace(old, new), [self.report])
        with self.assertRaises(ValueError):
            self.check_export(self.gui, self.log, [dict(self.report, width=1, height=4)])

    def test_producer_frame_rate_notation(self):
        for fps, duration in (("1e-05", "12000000.000"), ("2.4E+01", "5.000")):
            log = self.log.replace("fps=24", "fps="+fps).replace("decoded_duration=5.0",
                                                                  "decoded_duration="+duration)
            self.check_export(self.gui, log, [self.report])

    def test_unavailable_and_measured_values_cannot_mix(self):
        for old, new in (("C:/video tools/ffprobe.exe", "unavailable"),
                         ("dar=unset", "dar=unchecked"), ("sar=unset", "sar=unchecked")):
            with self.subTest(new=new), self.assertRaises(ValueError):
                self.check_export(self.gui, self.log.replace(old, new), [self.report])
        log = self.log.replace("C:/video tools/ffprobe.exe probe_source=ffprobe-json codec=h264 "
                               "container=mp4 sar=unset dar=unset", "unavailable probe_source=none "
                               "codec=unchecked container=unchecked sar=unchecked dar=unchecked")
        # Equal RGB24 byte counts cannot distinguish transposed dimensions.
        with self.assertRaises(ValueError):
            self.check_export(self.gui, log, [self.report])

    def test_empty_last_channel_survives_widget_serialization(self):
        from tools.testing.verify_look_assist_parity import gradation_channels
        three = "0;0;1;1;?" * 3
        self.assertEqual(gradation_channels(three), gradation_channels(three + "?"))
        self.assertEqual(gradation_channels(three)[3], ())
        with self.assertRaises(ValueError):
            gradation_channels(three[:-1])

    def test_multiline_posix_names(self):
        controls, start, verified, export = self.log.split("\n")
        for name in ("\n", "\n[BATCH]", "day\nnight", "day\r\nnight", "day\rnight",
                     "day\n[BATCH] RENDER_START take"):
            source = "/private/" + name + ".MLV"
            dest = "/private/" + name + ".mp4"
            def renamed(line):
                return line.replace("C:/Day/", "/private/").replace("C:/out/", "/private/").replace("sample", name)
            record = json.loads(export.split(" render ", 1)[1])
            record.update(input_clip=source, output=dest,
                          start_record=renamed(start), verified_record=renamed(verified))
            log = "\n".join([controls.replace("C:/Day/sample.MLV", json.dumps(source)[1:-1]),
                             renamed(start), renamed(verified), "[BATCH] LOOK_ASSIST render " + json.dumps(record)])
            log = "File " + source + " opened\nFile " + source[:-3] + "M00 opened\n" + log
            gui = dict(self.gui, input_clip=source)
            with self.subTest(name=name):
                self.check_export(gui, self.capture(gui, log, dest), [dict(self.report, clip=source)], complete=True)

    def test_mismatched_duration_and_out_of_order_export(self):
        controls, start, verified, export = self.log.split("\n")
        for log in (self.log.replace("fps=24", "fps=48"),
                    self.log.replace("decoded_duration=5.0", "decoded_duration=1.1"),
                    "\n".join([start, controls, verified, export]),
                    "\n".join([controls, start, export, verified])):
            with self.assertRaises(ValueError):
                self.check_export(self.gui, log, [self.report])
        self.check_export(self.gui, self.log.replace("decoded_duration=5.0", "decoded_duration=5.042"),
                          [self.report])

    def test_probe_matches_requested_format(self):
        for old, new in (("ffprobe-json codec=h264", "ffprobe-json codec=hevc"),
                         ("container=mp4 sar=", "container=mov sar="),
                         ("sar=unset", "sar=2:1"), ("ffprobe-json", "invalid")):
            with self.subTest(new=new), self.assertRaises(ValueError):
                self.check_export(self.gui, self.log.replace(old, new), [self.report])
        for probe in ("ffprobe-json", "ffmpeg-dump"):
            log = self.log.replace("ffprobe-json", probe).replace("container=mp4 sar=", "container=mov,mp4,m4a sar=")
            self.check_export(self.gui, log, [self.report])

    def test_equal_size_explicit_resize_is_valid(self):
        log = self.log.replace("scaled=false", "scaled=true").replace('"resize_width": 0', '"resize_width": 2')
        self.check_export(self.gui, log, [self.report])

    def test_gui_stretch_and_planned_geometry_must_agree(self):
        xml = self.gui["look_assist_receipt_xml"].replace("<stretchFactorX>1", "<stretchFactorX>2")
        gui = dict(self.gui, look_assist_receipt_xml=xml)
        report = dict(self.report, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())
        stretched = self.log.replace('"stretch_x": 1', '"stretch_x": 2')
        for log in (self.log, stretched, stretched.replace("scaled=false", "scaled=true")):
            with self.assertRaises(ValueError):
                self.check_export(gui, log, [report])
        log = stretched.replace("output=2x2 scaled=false", "output=4x2 scaled=true")
        log = log.replace("frame_bytes=12 dimensions=2x2", "frame_bytes=24 dimensions=4x2")
        self.check_export(gui, log, [report])

    def test_rawc_stretch_and_width_locked_resize(self):
        xml = self.gui["look_assist_receipt_xml"].replace("<stretchFactorY>1", "<stretchFactorY>0.3333")
        gui = dict(self.gui, look_assist_receipt_xml=xml)
        report = dict(self.report, receiptSha256=hashlib.sha256(xml.encode()).hexdigest(),
                      width=1808, height=2268, samples=1808*2268*3)
        log = self.log.replace("source=2x2 output=2x2 scaled=false", "source=1808x2268 output=1920x804 scaled=true")
        log = log.replace('"stretch_y": 1', '"stretch_y": 0.3333').replace('"resize_width": 0', '"resize_width": 1920')
        log = log.replace("frame_bytes=12 dimensions=2x2", f"frame_bytes={1920*804*3} dimensions=1920x804")
        self.check_export(gui, log, [report])
        with self.assertRaises(ValueError):
            self.check_export(gui, log.replace("1920x804", "1920x802")
                              .replace(str(1920*804*3), str(1920*802*3)), [report])

    def test_dot_only_stem_with_explicit_output(self):
        source, dest = "/private/.MLV", "/private/render.mp4"
        gui = dict(self.gui, input_clip=source)
        log = self.log.replace("C:/Day/sample.MLV", source).replace("C:/out/sample.mp4", dest)
        log = log.replace(" sample ", "  ")
        self.check_export(gui, self.capture(gui, log, dest), [dict(self.report, clip=source)], complete=True)

    def test_relative_paths_require_recorded_working_directory(self):
        body, row = self.log.rsplit(" render ", 1)
        for relative in ("../Day/sample.MLV", "sample.MLV", "C:sample.MLV", "/Day/sample.MLV"):
            for cwd in (None, "../Run", "C:/Other/Run", "D:/Day", "C:/other/Day"):
                record = dict(json.loads(row), open_path=relative)
                if cwd is not None:
                    record["working_directory"] = cwd
                with self.subTest(relative=relative, cwd=cwd), self.assertRaises(ValueError):
                    self.check_export(self.gui, body + " render " + json.dumps(record), [self.report])
        record = dict(json.loads(row), open_path="../Day/sample.MLV", working_directory="C:/Run")
        log = self.capture(self.gui, body + " render " + json.dumps(record))
        self.check_export(self.gui, log, [self.report], complete=True)
        for name in ("input=C:/Day/sample.MLV", "output=C:/out/sample.mp4"):
            with self.subTest(name=name), self.assertRaises(ValueError):
                self.check_export(self.gui, log.replace(name, name.replace("C:/", "../../Other/../Other/"), 1),
                                  [self.report], complete=True)
        for old, new in (("input=C:/Day/sample.MLV", "input=sample.MLV"),
                         ("output=C:/out/sample.mp4", "output=sample.mp4")):
            with self.assertRaises(ValueError):
                self.check_export(self.gui, log.replace(old, new, 1), [self.report], complete=True)

    def test_windows_relative_names_stop_at_the_drive_root(self):
        body, row = self.log.rsplit(" render ", 1)
        rel = "../../Day/sample.MLV"
        record = dict(json.loads(row), open_path=rel, working_directory="C:/Run")
        log = self.capture(self.gui, body + " render " + json.dumps(record))
        log = log.replace("input=C:/Day/sample.MLV", "input=" + rel, 1)
        log = log.replace("output=C:/out/sample.mp4", "output=../../../out/sample.mp4", 1)
        self.check_export(self.gui, log, [self.report], complete=True)
        for wrong in ("../../Other/sample.MLV", "../../day/sample.MLV"):
            with self.subTest(wrong=wrong), self.assertRaises(ValueError):
                self.check_export(self.gui, log.replace(rel, wrong), [self.report], complete=True)

    def test_relative_decoder_paths_with_markers(self):
        relative = "Day\n[BATCH] DONE archive/sample.MLV"
        source, dest = "/tmp/" + relative, "/private/sample.mp4"
        gui = dict(self.gui, input_clip=source)
        report = dict(self.report, clip=source)
        log = self.log.replace("C:/Day/sample.MLV", json.dumps(source)[1:-1]).replace("C:/out/sample.mp4", dest)
        body, export = log.rsplit(" render ", 1)
        record = dict(json.loads(export), open_path=relative, working_directory="/tmp")
        log = self.capture(gui, body + " render " + json.dumps(record), dest)
        start, rest = log.split("\n[BATCH] FILE ", 1)
        framed = "[BATCH] LOOK_ASSIST multiline " + json.dumps([start.replace(source, relative)])
        log = (framed + f"\nFile {relative} opened\nFile {relative[:-2]}00 not existing\n"
               + "[BATCH] FILE " + rest)
        self.check_export(gui, log, [report], complete=True)
        with self.assertRaises(ValueError):
            self.check_export(gui, log + "[BATCH] DONE archive/sample.MLV\n", [report], complete=True)

    def test_multiframe_dark_warning_with_multiline_path(self):
        path = "/tmp/cal\n[BATCH] FAIL calibration.MLV"
        xml = self.gui["look_assist_receipt_xml"].replace("</receipt>",
            f"<darkFrameFileName>{path}</darkFrameFileName><darkFrameEnabled>1</darkFrameEnabled></receipt>")
        gui = dict(self.gui, look_assist_receipt_xml=xml)
        report = dict(self.report, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())
        log = "DF: For proper use as a dark frame all frames of this MLV have to be averaged first:\n\n" + path + "\n" + self.log
        self.check_export(gui, log, [report])
        with self.assertRaises(ValueError):
            self.check_export(gui, log + "\n[BATCH] FAIL calibration.MLV", [report])

    def test_external_dark_frame_diagnostics_are_not_batch_events(self):
        path = "/private/cal\n[BATCH] FAIL dark.MLV"
        xml = self.gui["look_assist_receipt_xml"].replace("</receipt>",
            f"<darkFrameFileName>{path}</darkFrameFileName><darkFrameEnabled>1</darkFrameEnabled></receipt>")
        gui = dict(self.gui, look_assist_receipt_xml=xml)
        report = dict(self.report, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())
        log = f"File {path} opened\nFile {path[:-2]}00 not existing\n" + self.log
        self.check_export(gui, log, [report])
        with self.assertRaises(ValueError):
            self.check_export(gui, log + "\n[BATCH] FAIL dark.MLV", [report])

    def test_decoded_byte_count_must_fit_signed_64_bits(self):
        size = 2147483646
        dims = f"{size}x{size}"
        log = self.log.replace("output=2x2 scaled=false", f"output={dims} scaled=true")
        log = log.replace("frame_bytes=12 dimensions=2x2", f"frame_bytes={size*size*3} dimensions={dims}")
        log = log.replace('"resize_width": 0', f'"resize_width": {size}')
        with self.assertRaises(ValueError):
            self.check_export(self.gui, log, [self.report])

    def test_gui_cut_must_include_rendered_interval(self):
        for start, end in ((1, 1), (2, 120), (0, 120), (10, 5)):
            xml = self.gui["look_assist_receipt_xml"].replace("<cutIn>1", f"<cutIn>{start}")
            xml = xml.replace("<cutOut>120", f"<cutOut>{end}")
            report = dict(self.report, frame=59, receiptSha256=hashlib.sha256(xml.encode()).hexdigest())
            with self.subTest(start=start, end=end), self.assertRaises(ValueError):
                self.check_export(dict(self.gui, look_assist_receipt_xml=xml), self.log, [report])

    def test_cli_reads_literal_carriage_returns(self):
        from tools.testing.verify_look_assist_parity import read_batch_log
        path = Mock(spec=Path)
        path.read_bytes.return_value = b"[BATCH] RENDER_START day\ra codec=h264\r\n"
        self.assertEqual(read_batch_log(path), "[BATCH] RENDER_START day\ra codec=h264\r\n")

    def test_matching_controls_and_frame(self):
        self.assertEqual(self.check_export(self.gui, self.log, [self.report])["samples"], 12)

    def test_prior_gui_wb_frame_and_dynamic_drift_are_detected(self):
        for key, value in (("temperature", 5780), ("tint", 10), ("analysis_frame", 160),
                           ("curve", ""), ("raw_white", 6000), ("settle_smoke_stable", False)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                self.check_export({**self.gui, "look_assist_" + key: value}, self.log, [self.report])

    def test_wrong_frame_evidence_and_stale_receipts_are_rejected(self):
        for changed in ({"receiptSha256": "0" * 64}, {"clip": "other.MLV"}, {"mismatchedSamples": 1},
                        {"gradeFingerprintsMatch": False}, {"samples": 0}):
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                self.check_export(self.gui, self.log, [{**self.report, **changed}])
        with self.assertRaises(ValueError):
            self.check_export(self.gui, self.log, [])
        self.gui["look_assist_receipt_xml"] = self.gui["look_assist_receipt_xml"].replace("5970", "5780")
        with self.assertRaises(ValueError):
            self.check_export(self.gui, self.log, [self.report])
