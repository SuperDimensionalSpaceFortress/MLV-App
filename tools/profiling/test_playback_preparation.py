"""Offline preparation checks. No player or media required."""
import hashlib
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
        prefix + "playback_smoke.start session=1 position=0 cut_in=1 cut_out=937 scale_request=1"]


def check(rows, **kwargs):
    raw = "\r\n".join(rows).encode()
    return verify(raw, hashlib.sha256(raw).hexdigest(), **kwargs)


KEYS = "0:120:6100:4;936:140:6200:5"
CURVE = hashlib.sha256(KEYS.encode()).hexdigest()


def measured_trace():
    rows = trace()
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
        prefix + "play.toggled.begin checked=0 position=599",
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
        for i in (0, 8, 9, 10, 12, 13):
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
                (11, "action_checked=1", "action_checked=0"), (12, "checked=0", "checked=1")]:
            rows = measured_trace()
            self.assertIn(old, rows[index])
            rows[index] = rows[index].replace(old, new)
            with self.subTest(index=index, change=new), self.assertRaises(ValueError):
                check(rows, require_measured=True)
        for i in (1, 7, 8, 9, 10, 11):
            rows = measured_trace()
            with self.subTest(duplicate=i), self.assertRaises(ValueError):
                check(rows[:i+1] + rows[i:], require_measured=True)


class Preparation(unittest.TestCase):
    def test_a_second_eligibility_flag_cannot_hide_in_one_record(self):
        for sep in ("\r", "\v", "\f", "\x85", "\u2028", "\u2029"):
            rows = trace()
            rows[4] += sep + "eligible=0"
            with self.subTest(sep=sep), self.assertRaises(ValueError):
                check(rows)

    def test_order_and_independent_setup_time(self):
        self.assertEqual(dict(keyframes=13, preparation_ms=9010, final_precheck_ms=10322,
                              position=0), check(trace()))

    def test_play_before_delivery(self):
        rows = trace()
        with self.assertRaisesRegex(ValueError, "before keyframe"):
            check([rows[0], rows[-1], *rows[1:-1]])

    def test_missing_or_repeated_event(self):
        rows = trace()
        for i in range(len(rows)):
            with self.assertRaises(ValueError):
                check(rows[:i] + rows[i+1:])
            with self.assertRaises(ValueError):
                check(rows[:i] + rows[i: i+1] + rows[i:])

    def test_bad_evidence(self):
        with self.assertRaises(ValueError):
            verify(b"untrusted", "0" * 64)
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
