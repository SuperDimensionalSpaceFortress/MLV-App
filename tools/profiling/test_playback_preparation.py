"""Offline preparation checks. No player or media required."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from tools.profiling.playback_preparation import verify


def trace():
    prefix = "[2026-12-23T07:08:16.746Z] [INFO] [0x28ea0] "
    rows = [
        "look_assist.dynamic.sample_start cut_in=0 cut_out=936 anchor=889",
        "look_assist.dynamic.sample_complete keyframes=13 dynamic=1",
        "automation.look_assist_precheck site=gui-smoke eligible=1 wait_ms=9010 reason=candidate",
        "gui_smoke.look_assist_settle enabled=1 diagnostics_valid=1 wait_ms=9010 position=0 scene=shade",
        "automation.look_assist_precheck site=gui-smoke-measured eligible=1 wait_ms=10322 reason=candidate",
        "play_gate.reserved site=gui-smoke-measured position=0 cut_in=1 cut_out=937",
    ]
    return [prefix + "interaction_trace event=" + row for row in rows] + [
        prefix + "playback_smoke.start session=1 position=0 cut_in=1 cut_out=937 scale_request=1",
        prefix + "playback_smoke.measured_session id=1",
        prefix + 'playback_smoke.summary session=1 reason=play-stop presented_frames=599 start_position=0 gui_fps_status_text="Playback: 23 fps"'
        " run_nonce=" + "7" * 32]


NONCE = "7" * 32


def written(rows):
    """These lines, and behind a summary the line that the app always writes next."""
    if "playback_smoke.summary " in rows[-1]:
        rows = [*rows, "[2026-12-23T07:08:16.746Z] [INFO] [0x28ea0] playback_smoke.summary_bad_frames session=1 bad_frames_skipped=0 bad_frames_known=0"]
    return ("\r\n".join(rows) + "\r\n").encode()


def check(rows, **kwargs):
    raw = written(rows)
    return verify(raw, hashlib.sha256(raw).hexdigest(), nonce=NONCE, **kwargs)


KEYS = "0:120:6100:4;936:140:6200:5"
CURVE = hashlib.sha256(KEYS.encode()).hexdigest()


def measured_trace():
    *rows, marker, summary = trace()
    prefix = rows[0].split("look_assist.", 1)[0]
    rows[0] += " raw_fixes_enabled=1 inputs_sha256=" + "1" * 64
    rows[1] = rows[1].replace("keyframes=13", "keyframes=2")
    rows[1] += (" curve_source=measured measured_keyframes=2 measured_dynamic=1"
                f" keys={KEYS} measured_keys={KEYS}"
                " trim_exp=0 trim_temp=0 trim_tint=0 measured=1 open_generation=7"
                " curve_sha256=" + CURVE + " binding_sha256=" + "3" * 64)
    rows.insert(1, prefix + "look_assist.dynamic.sampler mode=child fallback=none elapsed_ms=8750 curve_sha256=" + CURVE)
    cut = " checked=1 file_loaded=1 position=0 cut_in=1 cut_out=937"
    rows.insert(-1, prefix + "play.toggled.begin" + cut)
    return rows + [
        prefix + "play.toggled.end checked=1 position=0",
        prefix + "play.triggered.begin action_checked=1" + cut,
        prefix + "play.triggered.end checked=1 action_checked=1 position=0 open_generation=7 play_raw=1"
        " play_iso=1 play_interp=1 play_alias=0 play_fullres=1 play_force_mean=0 play_disable_alias=0"
        " binding_sha256=" + "3" * 64,
        marker,
        prefix + "play.toggled.begin checked=0 position=599",
        summary,
        prefix + "play.toggled.end checked=0 position=599",
    ]


class MeasuredGrade(unittest.TestCase):
    def test_grade_survives_play(self):
        rows = measured_trace()
        result = check(rows, require_measured=True)
        self.assertEqual(("child", 8750, CURVE),
                         (result["sampler"], result["sampling_ms"], result["curve_sha256"]))
        rows[1] = rows[1].replace("mode=child fallback=none", "mode=inprocess fallback=child_exit_15")
        self.assertEqual("child_exit_15", check(rows, require_measured=True)["fallback"])

    def test_the_delivered_grade_is_the_one_of_the_sampling_that_was_asked_for(self):
        # Review finding A3 of 1f4df782. The app writes one digest of the inputs in both records. Logs from before that hold it in the first only.
        for options in (dict(require_measured=True), dict(require_play_scale=True)):
            for digest in ("1" * 64, "2" * 64, "1" * 63, ""):
                rows = measured_trace()
                rows[2] += " inputs_sha256=" + digest
                rows[11] += " play_scale=1"
                with self.subTest(digest=digest[:2], options=options):
                    if digest == "1" * 64:
                        self.assertEqual(check(rows, **options)["inputs_sha256"], digest)
                    else:
                        with self.assertRaisesRegex(ValueError, "the delivered grade is not of the sampling that was asked for"):
                            check(rows, **options)

    def test_the_help_says_that_only_the_measured_modes_compare_the_digests(self):
        # Hardening asked for on 2bf6af92. The default mode returns no digest and compares none.
        from tools.profiling import playback_preparation
        rows = trace()
        rows[0] += " inputs_sha256=" + "1" * 64
        rows[1] += " inputs_sha256=" + "2" * 64
        self.assertEqual(check(rows), check(trace()))
        self.assertIn("With --require-measured or --require-play-scale the sampling's request and its delivery must name one inputs_sha256. "
                      "The default mode does not compare them.", " ".join(playback_preparation.__doc__.split()))

    def test_no_measurement_credit_for_precheck_alone(self):
        with self.assertRaises(ValueError):
            check(trace(), require_measured=True)

    def test_rejects_conflicting_effective_scale_even_when_request_is_full(self):
        for value in ("0", "2", "4", "8", "01", "bad", "", '"1"', "1 play_scale=1"):
            rows = measured_trace()
            rows[11] += " play_scale=" + value
            with self.subTest(value=value), self.assertRaises(ValueError):
                check(rows, require_measured=True)
        rows = measured_trace()
        rows[11] = rows[11].replace("play_disable_alias=0", "play_disable_alias=1 play_scale=1")
        with self.assertRaises(ValueError):
            check(rows, require_measured=True)

    def test_full_resolution_evidence_must_come_from_the_start_trigger(self):
        rows = measured_trace()
        self.assertNotIn("scale", check(rows, require_measured=True)["runtime"])
        with self.assertRaises(ValueError):
            check(rows, require_play_scale=True)
        for i in (0, 8, 9, 10, 12, 13, 14):
            misplaced = rows.copy()
            misplaced[i] += " play_scale=1"
            with self.subTest(index=i), self.assertRaises(ValueError):
                check(misplaced, require_play_scale=True)
        rows[11] += " play_scale=1"
        self.assertEqual(1, check(rows, require_play_scale=True)["runtime"]["scale"])
        rows[2] = rows[2].replace("measured=1", "measured=0")
        with self.assertRaises(ValueError):
            check(rows, require_play_scale=True)

    def test_a_delivered_curve_that_is_not_the_measured_one_is_no_measured_grade(self):
        # The app says so itself, in words and in both key lists. A matching digest beside it proves nothing.
        for old, new in [
                ("curve_source=measured", "curve_source=saved_edit"), ("curve_source=measured", "curve_source=live_trim"),
                (" keys=0:120:", " keys=0:999:"), (" measured_keys=0:120:", " measured_keys=0:999:"),
                ("measured_keyframes=2", "measured_keyframes=1"), ("measured_dynamic=1", "measured_dynamic=0"),
                (" curve_source=measured", ""), (" keys=0:120:6100:4;936:140:6200:5", " keys="),
                (" keys=0:120:6100:4;936:140:6200:5 measured_keys=0:120:6100:4;936:140:6200:5", ""),
                ("keyframes=2 dynamic=1", "keyframes=3 dynamic=1")]:
            for options in (dict(require_measured=True), dict(require_play_scale=True)):
                rows = measured_trace()
                rows[11] += " play_scale=1"
                self.assertIn(old, rows[2])
                rows[2] = rows[2].replace(old, new, 1)
                with self.subTest(change=new, options=options), self.assertRaises(ValueError):
                    check(rows, **options)
        rows = measured_trace()   # both records agree on a digest that is not the digest of the keys they print
        rows[1], rows[2] = (row.replace(CURVE, "5" * 64) for row in rows[1:3])
        with self.assertRaisesRegex(ValueError, "not the measured one"):
            check(rows, require_measured=True)

    def test_rejects_partial_stale_changed_or_repeated_grade(self):
        for index, old, new in [
                (1, "fallback=none", "fallback=child_exit_15"), (1, CURVE, "5" * 64),
                (2, "measured=1", "measured=0"), (2, "trim_exp=0", "trim_exp=1"),
                (2, "open_generation=7", "open_generation=18446744073709551616"),
                (7, "position=0", "position=99"), (9, "checked=1", "checked=0"),
                (10, "cut_out=937", "cut_out=42"), (11, "open_generation=7", "open_generation=8"),
                (11, "3" * 64, "4" * 64), (11, "play_raw=1", "play_raw=0"),
                (11, "play_iso=1", "play_iso=3"), (11, "position=0", "position=0 position=4"),
                (11, "action_checked=1", "action_checked=0"), (13, "checked=0", "checked=1")]:
            rows = measured_trace()
            self.assertIn(old, rows[index])
            rows[index] = rows[index].replace(old, new)
            with self.subTest(index=index, change=new), self.assertRaises(ValueError):
                check(rows, require_measured=True)
        for i in (1, 7, 8, 9, 10, 11, 12, 14):
            rows = measured_trace()
            with self.subTest(duplicate=i), self.assertRaises(ValueError):
                check(rows[:i+1] + rows[i:], require_measured=True)

    def curve(self, keys, **changes):
        rows = [row.replace(KEYS, keys).replace(CURVE, hashlib.sha256(keys.encode()).hexdigest()) for row in measured_trace()]
        rows[2] = rows[2].replace("keyframes=2", f"keyframes={keys.count(';') + 1}")
        return check(rows, require_measured=True)

    def test_only_a_curve_the_app_would_parse_is_a_measured_grade(self):
        self.assertEqual(self.curve("0:-400:2000:-100;500:0:6100:0;936:400:10000:100")["keyframes"], 3)
        for keys in ("0:120:6100:4;0:140:6200:5", "936:120:6100:4;0:140:6200:5", "0:120:6100:4;937:140:6200:5",
                     "-1:120:6100:4;936:140:6200:5", "0:401:6100:4;936:140:6200:5", "0:120:1999:4;936:140:6200:5",
                     "0:120:10001:4;936:140:6200:5", "0:120:6100:-101;936:140:6200:5", "00:120:6100:4;936:140:6200:5",
                     "0:-0:6100:4;936:140:6200:5", "0:0120:6100:4;936:140:6200:5"):
            with self.subTest(keys=keys), self.assertRaisesRegex(ValueError, "no valid keyframe curve"):
                self.curve(keys)

    def test_generated_curves_follow_the_parser_of_the_app(self):
        # The oracle builds the numbers and knows whether LookAssistKeyframeCurve::parse() takes them, and whether they
        # lie in the cut (0 to 936). It never reads the text back.
        import random
        rng = random.Random(1225)
        for _ in range(600):
            points = [[f, rng.randint(-400, 400), rng.randint(2000, 10000), rng.randint(-100, 100)]
                      for f in sorted(rng.sample(range(937), rng.randint(2, 6)))]
            texts = [[str(v) for v in p] for p in points]
            good = rng.random() < 0.4
            if not good:
                at, field = rng.randrange(1, len(points)), rng.randrange(4)
                texts[at][field] = rng.choice((
                    [str(points[at - 1][0]), "937", "0" + texts[at][0]], ["401", "-401", "0" + str(abs(points[at][1])), "-0"],
                    ["1999", "10001", "0" + texts[at][2]], ["101", "-101", "0" + str(abs(points[at][3]))])[field])
            keys = ";".join(":".join(t) for t in texts)
            with self.subTest(keys=keys):
                if good:
                    self.assertEqual(self.curve(keys)["keyframes"], len(points))
                else:
                    with self.assertRaises(ValueError):
                        self.curve(keys)

    def test_sampling_fits_inside_the_preparation_around_it(self):
        for elapsed, good in (("8750", True), ("9010", True), ("9011", False), ("180000", False), ("18446744073709551615", False)):
            rows = measured_trace()
            rows[1] = rows[1].replace("elapsed_ms=8750", "elapsed_ms=" + elapsed)
            with self.subTest(elapsed=elapsed):
                if good:
                    self.assertEqual(check(rows, require_measured=True)["sampling_ms"], int(elapsed))
                else:
                    with self.assertRaisesRegex(ValueError, "sampling took longer|out of range"):
                        check(rows, require_measured=True)


class GradeHeldThroughPlay(unittest.TestCase):
    """PLAYBACK-FRAME-HANDOFF-LAND-1 r7: a grade change the app logs during Play ends the measured grade."""

    def with_line(self, line, at):
        rows = measured_trace()
        return rows[:at] + [rows[0].split("interaction_trace", 1)[0] + line] + rows[at:]

    def exposure(self, applied):
        return (f"gui_smoke.mid_session_exposure_change requested=1 applied={applied} elapsed_ms=500 exposure_before=120 "
                "exposure_after=160 delta=40 cache_generation_before=10 cache_generation_after=11 cache_valid_before=1 "
                "cache_valid_after=0 frame_changed=1 position=12")

    def test_an_exposure_change_during_play_is_refused(self):
        expected = check(measured_trace(), require_measured=True)
        stop = len(measured_trace()) - 2
        for at in (10, 13, stop):
            with self.subTest(at=at):
                with self.assertRaisesRegex(ValueError, "grade changed during Play"):
                    check(self.with_line(self.exposure(1), at), require_measured=True)
                self.assertEqual(check(self.with_line(self.exposure(0), at), require_measured=True), expected)
        refused = "gui_smoke.mid_session_exposure_change requested=1 applied=0 reason=invalid_at_ms"
        self.assertEqual(check(self.with_line(refused, 10), require_measured=True), expected)

    def warned(self, line, at):
        rows = self.with_line(line, at)
        rows[at] = rows[at].replace("[INFO]", "[WARNING]")
        return rows

    def test_the_warning_of_an_invalid_exposure_setting_changes_nothing(self):
        # The input of review finding A2 of 51d54655: AT_MS=abc, and AT_MS=500 with DELTA=abc. The app writes both as a warning.
        step = "gui_smoke.mid_session_exposure_change"
        for options in (dict(require_measured=True), dict(require_play_scale=True)):
            whole = measured_trace()
            whole[11] += " play_scale=1"
            expected = check(whole, **options)
            def warned(line, at, level="WARNING"):
                prefix = whole[0].split("interaction_trace", 1)[0].replace("INFO", level)
                return check([*whole[:at], prefix + line, *whole[at:]], **options)
            for at in range(len(whole) + 1):
                for reason in ("invalid_at_ms", "invalid_delta"):
                    with self.subTest(at=at, reason=reason, options=options):
                        self.assertEqual(warned(f"{step} requested=1 applied=0 reason={reason}", at), expected)
                for fields in ("applied=1", "applied=00", "applied=", "requested=1", "applied=0 applied=1", "applied=0 APPLIED=1"):
                    with self.subTest(at=at, fields=fields, options=options), self.assertRaises(ValueError):
                        warned(f"{step} {fields}", at)
            for level in ("ERROR", "CRITICAL", "DEBUG", "FATAL", "Warning", "WARN", "INFO WARNING", ""):
                with self.subTest(level=level, options=options), self.assertRaisesRegex(ValueError, "log framing"):
                    warned(f"{step} requested=1 applied=0", 13, level)
            with self.assertRaisesRegex(ValueError, "log framing"):
                warned(step + "-x applied=0", 13)

    def test_no_other_record_may_be_a_warning(self):
        for rows, options in ((trace(), {}), (measured_trace(), dict(require_measured=True))):
            for i in range(len(rows)):
                bad = [row.replace("[INFO]", "[WARNING]") if i == at else row for at, row in enumerate(rows)]
                with self.subTest(i=i, options=options), self.assertRaisesRegex(ValueError, "log framing"):
                    check(bad, **options)
        with self.assertRaisesRegex(ValueError, "log framing"):
            check(self.warned("interaction_trace event=look_assist.apply.result ok=1", 0), require_measured=True)

    def test_a_look_applied_or_switched_during_play_is_refused_and_not_before_it(self):
        expected = check(measured_trace(), require_measured=True)
        play = next(i for i, row in enumerate(measured_trace()) if "playback_smoke.start" in row)
        stop = next(i for i, row in enumerate(measured_trace()) if "playback_smoke.summary" in row)
        for name in ("look_assist.apply.result", "look_assist.toggle.begin", "look_assist.dynamic.toggle"):
            line = "interaction_trace event=" + name + " checked=0 detail=free text"
            for at in range(len(measured_trace()) + 1):
                with self.subTest(name=name, at=at):
                    if play < at <= stop:
                        with self.assertRaisesRegex(ValueError, "grade changed during Play"):
                            check(self.with_line(line, at), require_measured=True)
                    else:
                        self.assertEqual(check(self.with_line(line, at), require_measured=True), expected)

    def test_the_line_of_a_trigger_alone_does_not_end_play(self):
        # Open item A5 of r8. A trigger line with checked=0 and no stop: a grade change after it was let through.
        head = measured_trace()[:13]
        prefix = head[0].split("look_assist.", 1)[0]
        for name in ("play.triggered.begin", "play.triggered.end", "play.toggled.begin", "play.toggled.end"):
            alone = [*head, prefix + name + " checked=0 position=12"]
            with self.subTest(name=name):
                with self.assertRaisesRegex(ValueError, "went on and ended"):
                    check(alone, require_measured=True)
                changed = [*alone, prefix + "look_assist.apply.result ok=1", *measured_trace()[13:]]
                with self.assertRaisesRegex(ValueError, "grade changed during Play"):
                    check(changed, require_measured=True)

    def test_a_tag_inside_a_quoted_path_is_no_event(self):
        import random
        rng = random.Random(1225)
        names = ["playback_smoke.start", "playback_smoke.measured_session", "playback_smoke.summary", "interaction_trace event=play_gate.reserved",
                 "interaction_trace event=play.toggled.begin", "interaction_trace event=look_assist.dynamic.sample_complete",
                 "gui_smoke.mid_session_exposure_change", "interaction_trace event=look_assist.apply.result"]
        parts = ["C:/! Evidence", "a b", "checked=0", "[INFO]", "(z)", " "]
        for rows, options in ((trace(), {}), (measured_trace(), dict(require_measured=True))):
            expected = check(rows, **options)
            prefix = rows[0].split("interaction_trace", 1)[0]
            for _ in range(200):
                path = "/".join(rng.choice(parts + names) for _ in range(rng.randint(1, 4))) + "/" + rng.choice(names) + " proof"
                line = prefix + f'interaction_trace event=gui_smoke.window_screenshot ok=1 path="{path}"'
                at = rng.randint(0, len(rows))
                with self.subTest(path=path, at=at, options=options):
                    self.assertEqual(check(rows[:at] + [line] + rows[at:], **options), expected)


class ThePlayWentOnAndEnded(unittest.TestCase):
    """PLAYBACK-FRAME-HANDOFF-LAND-1 r15, finding 3 of sol's review of 8c631e11: a log cut off at the start of the measured Play."""

    MODES = (dict(), dict(require_measured=True), dict(require_play_scale=True))

    def rows(self, options):
        rows = measured_trace() if options else trace()
        if options:
            rows[11] += " play_scale=1"
        return rows

    def test_the_input_of_the_review(self):
        for options in self.MODES:
            rows = self.rows(options)
            at = next(i for i, row in enumerate(rows) if row.endswith("measured_session id=1"))
            with self.subTest(options=options), self.assertRaisesRegex(ValueError, "went on and ended"):
                check(rows[:at + 1], **options)

    def test_no_cut_off_log_gives_a_result(self):
        # Every length in bytes. Nothing short of the first byte after the summary's line gives a result; from there on each length does.
        for options in self.MODES:
            raw = written(self.rows(options))
            expected = check(self.rows(options), **options)
            whole = raw.index(b"\n", raw.index(b"playback_smoke.summary")) + 2
            for size in range(1, whole):
                part = raw[:size]
                with self.subTest(size=size, options=options), self.assertRaises(ValueError):
                    verify(part, hashlib.sha256(part).hexdigest(), nonce=NONCE, **options)
            for size in range(whole, len(raw) + 1):
                part = raw[:size]
                with self.subTest(size=size, options=options):
                    self.assertEqual(verify(part, hashlib.sha256(part).hexdigest(), nonce=NONCE, **options), expected)

    def test_only_the_end_of_this_play_counts(self):
        for options in self.MODES:
            rows = self.rows(options)
            expected = check(rows, **options)
            at = next(i for i, row in enumerate(rows) if "playback_smoke.summary" in row)
            def changed(old, new):
                self.assertIn(old, rows[at])
                return check([*rows[:at], rows[at].replace(old, new), *rows[at + 1:]], **options)
            self.assertEqual(changed("play-stop", "visual-capture"), expected)
            for old, new in (("session=1", "session=2"), ("play-stop", "play-restart"), ("reason=play-stop ", ""),
                             ("presented_frames=599", "presented_frames=1"), ("presented_frames=599", "presented_frames=0"),
                             ("presented_frames=599 ", ""), ("start_position=0", "start_position=7"), ("start_position=0 ", "")):
                with self.subTest(options=options, new=new), self.assertRaises(ValueError):
                    changed(old, new)
            for name, bad in dict(before_the_marker=[*rows[:at - (2 if options else 1)], rows[at], *rows[at - (2 if options else 1):at], *rows[at + 1:]],
                                  first=[rows[at], *rows[:at], *rows[at + 1:]], twice=[*rows, rows[at]]).items():
                with self.subTest(options=options, name=name), self.assertRaises(ValueError):
                    check(bad, **options)


class CurveOfTheDefaultMode(unittest.TestCase):
    """Without --require-measured a delivered curve that the app could not parse is still no dynamic preparation."""

    def delivered(self, keys, count):
        rows = trace()
        rows[1] = rows[1].replace("keyframes=13", f"keyframes={count}") + f" curve_source=measured keys={keys} measured_keys={keys}"
        return check(rows)

    def test_a_curve_the_app_would_reject_is_refused(self):
        self.assertEqual(self.delivered(KEYS, 2)["keyframes"], 2)
        for keys, count in (("900:999:10001:101;10:140:6200:5", 2), ("0:120:6100:4", 2), (KEYS, 3), ("", 2), ("0:1;936:1", 2),
                            ("0:120:6100:4;937:140:6200:5", 2), ("00:120:6100:4;936:140:6200:5", 2)):
            with self.subTest(keys=keys, count=count), self.assertRaises(ValueError):
                self.delivered(keys, count)


class Preparation(unittest.TestCase):
    def test_the_prepared_play_is_the_one_the_app_calls_measured(self):
        for old, new in (("id=1", "id=2"), ("id=1", "id=1 id=2"), ("id=1", "id=1\rid=2"), ("id=1", "session=1"), ("id=1", "id=1 x=1")):
            for rows, options in ((trace(), {}), (measured_trace(), dict(require_measured=True))):
                rows = [row.replace(old, new) if "measured_session" in row else row for row in rows]
                with self.subTest(new=new, options=options), self.assertRaises(ValueError):
                    check(rows, **options)

    def test_letter_case_and_source_location_follow_the_hand_off_reader(self):
        where = " (D:/! made up (x86)/qt/MainWindow.cpp:27464)"
        self.assertEqual(check([row + where for row in trace()]), check(trace()))
        self.assertEqual(check([row + where for row in measured_trace()], require_measured=True),
                         check(measured_trace(), require_measured=True))
        rows = trace()
        rows[4] += " ELIGIBLE=0"
        with self.assertRaisesRegex(ValueError, "duplicate field"):
            check(rows)

    def test_a_second_eligibility_flag_cannot_hide_in_one_record(self):
        for sep in ("\r", "\v", "\f", "\x85", "\u2028", "\u2029"):
            rows = trace()
            rows[4] += sep + "eligible=0"
            with self.subTest(sep=sep), self.assertRaises(ValueError):
                check(rows)

    def test_order_and_independent_setup_time(self):
        self.assertEqual(dict(keyframes=13, preparation_ms=9010, final_precheck_ms=10322,
                              position=0), check(trace()))

    def test_a_whole_log_with_another_digest_is_refused(self):
        # The bytes of test_bad_evidence are no log and are refused without the digest too. These are a healthy log.
        with self.assertRaisesRegex(ValueError, "receipt log digest mismatch"):
            verify(written(trace()), "0" * 64, nonce=NONCE)

    def test_the_command_line_wants_the_nonce_of_the_launch(self):
        raw = written(trace())
        with tempfile.TemporaryDirectory() as folder:
            log = Path(folder) / "run.log"
            log.write_bytes(raw)
            def call(*more):
                return subprocess.run([sys.executable, str(Path(__file__).with_name("playback_preparation.py")), str(log), "--sha256",
                                       hashlib.sha256(raw).hexdigest(), *more], capture_output=True, text=True)
            good = call("--nonce", NONCE)
            self.assertEqual((good.returncode, json.loads(good.stdout)), (0, check(trace())))
            for more, said in (((), "--nonce"), (("--nonce", "none"), "wrong run"), (("--nonce", NONCE[:-1]), "wrong run")):
                with self.subTest(more=more):
                    bad = call(*more)
                    self.assertEqual((bad.returncode, bad.stdout), (2, ""))
                    self.assertIn(said, bad.stderr)

    def test_play_before_delivery(self):
        rows = trace()
        with self.assertRaisesRegex(ValueError, "before keyframe"):
            check([rows[0], rows[6], *rows[1:6], *rows[7:]])

    def test_missing_or_repeated_event(self):
        rows = trace()
        for i in range(len(rows)):
            with self.assertRaises(ValueError):
                check(rows[:i] + rows[i+1:])
            with self.assertRaises(ValueError):
                check(rows[:i] + rows[i: i+1] + rows[i:])

    def test_bad_evidence(self):
        with self.assertRaises(ValueError):
            verify(b"untrusted", "0" * 64, nonce=NONCE)
        for i, old, new in [(0, "936", "935"), (1, "13", "1"), (1, "dynamic=1", "dynamic=0"),
                            (2, "eligible=1", "eligible=0"), (3, "9010", "9011"),
                            (4, "10322", "180000"), (4, "10322", "2"),
                            (5, "position=0", "position=1"), (5, "reserved", "refused"),
                            (6, "scale_request=1", "scale_request=4"),
                            (6, "session=1", "session=2 session=1"), (6, "28ea0", "123")]:
            rows = trace()
            rows[i] = rows[i].replace(old, new)
            with self.subTest(change=new), self.assertRaises(ValueError):
                check(rows)
