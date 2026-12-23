"""Standalone synthetic logs. No media, device, timing or launch required."""
import hashlib
import unittest

from tools.profiling.playback_blur_upload import inspect_log
from tools.profiling.test_playback_handoffs import NONCE, log


def example(route="pbo"):
    prefix = log().split("playback_smoke.", 1)[0] + "playback_smoke."
    empty = route == "none"
    parts = {"pbo": (10, 50, 0), "client": (0, 0, 60),
             "pbo_then_client": (10, 0, 50), "none": (0, 0, 0)}
    mapped, texsub, client = parts[route]
    tags = [
        "slip_summary session=1 present_setup_over_50ms=3 present_setup_over_50ms_startup=2 "
        "present_setup_over_50ms_steady=1 present_setup_max_steady_ms=80.000 "
        "present_setup_max_steady_part=program present_setup_max_steady_frame=7",
        f"blur_upload_split session=1 frame={-1 if empty else 6} total_ms={0 if empty else 61}.000 "
        f"route={route} gen_ms=0.000 bind_ms=0.000 bufferdata_ms=0.000 map_ms={mapped}.000 "
        f"pack_ms=0.000 unmap_ms=0.000 texsub_ms={texsub}.000 client_ms={client}.000 "
        f"other_ms={0 if empty else 1}.000 sampling_active={'0' if empty else 'unknown'}",
        "gpu_window_swaps session=1 window_active=1 telemetry_enabled=1 frames_presented=9 "
        "swaps=10 new_frame_swaps=8 new_frame_max_gap_ms=123.456",
    ]
    return log().split(prefix + "handoffs", 1)[0] + "".join(prefix + t + "\r\n" for t in tags)


def check(text, nonce=NONCE, digest=None, pace="paced"):
    raw = text.encode()
    return inspect_log(raw, digest or hashlib.sha256(raw).hexdigest(), nonce, pace=pace)


class BlurUpload(unittest.TestCase):
    def test_separate_maxima_and_attempts(self):
        for route in ("pbo", "client", "pbo_then_client"):
            result = check(example(route))
            attempt = result["slowest_steady_upload_attempt"]
            self.assertEqual(attempt["frame"], 6)
            self.assertEqual(attempt["sampling_during_this_present"], "unknown")
            self.assertEqual(sum(attempt["parts_us"].values()), 61000)
            self.assertEqual(result["slowest_steady_setup"]["frame"], 7)
            self.assertEqual(result["new_frame_max_gap_including_edges_us"], 123456)
            self.assertEqual(result["setup_over_50ms"], {"startup": 2, "steady": 1})

    def test_no_upload(self):
        self.assertIsNone(check(example("none"))["slowest_steady_upload_attempt"])
        with self.assertRaises(ValueError):
            check(example("none").replace("frame=-1", "frame=6"))

    def test_bound_log(self):
        for text, kwargs in [(example(), dict(nonce="0"*32)), (example(), dict(digest="0"*64)),
                             (example()*2, {}), (log(), {})]:
            with self.assertRaises(ValueError):
                check(text, **kwargs)

    def test_unpaced(self):
        row = example().replace("pace_summary", "pace_unpaced session=1 active=1 drop_frame=0 "
                                f"run_nonce={NONCE}\r\n" + log().split("start session", 1)[0] + "pace_summary")
        row = row.replace("cut_in=1", "drop_frame=0 cut_in=1")
        self.assertEqual(check(row, pace="unpaced")["new_frame_swaps"], 8)
        with self.assertRaises(ValueError):
            check(row)
        with self.assertRaises(ValueError):
            check(example(), pace="unpaced")
        with self.assertRaises(ValueError):
            check(row.replace("active=1 drop_frame=0", "active=1 drop_frame=1"), pace="unpaced")

    def test_bad_data(self):
        for old, new in [
                ("over_50ms=3", "over_50ms=2"), ("80.000", "49.999"), ("frame=6", "frame=937"),
                ("frame=6", "frame=6 frame=7"), ("frame=6", "frame=6\rframe=7"),
                ("unknown", "false"), ("61.000", "61.006"), ("50.000", "5e1"),
                ("route=pbo", "route=client"), ("route=pbo ", "route=pbo_then_client "),
                ("session=1 frame=6", "session=2 frame=6"), ("play-stop", "abort"),
                ("wrapped=0", "wrapped=1"), ("scale_active_last=1", "scale_active_last=2"),
                ("cpu_frames=0", "cpu_frames=1"), ("frames_presented=9", "frames_presented=8"),
                ("new_frame_swaps=8", "new_frame_swaps=11"), ("blur_upload_split", "old_header")]:
            self.assertIn(old, example())
            with self.subTest(old=old, new=new), self.assertRaises(ValueError):
                check(example().replace(old, new, 1))


if __name__ == "__main__":
    unittest.main()
