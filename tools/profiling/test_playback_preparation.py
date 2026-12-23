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


def check(rows):
    raw = "\r\n".join(rows).encode()
    return verify(raw, hashlib.sha256(raw).hexdigest())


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
