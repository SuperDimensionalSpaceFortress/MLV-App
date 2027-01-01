"""Synthetic receipts only. No device, GPU, media or launch required."""
import contextlib
import hashlib
import io
import itertools
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest import mock

from tools.profiling.playback_handoffs import COLUMNS, CPU_COLUMNS, KIND_COLUMNS, PIPELINES, TIMED_COLUMNS, TRACE_COLUMNS, audit


NONCE = "abc3" * 8
RENDER_COLUMNS = KIND_COLUMNS + ",render_failed"     # what the app writes now
TEXTURE = "gpu_texture_no_readback"


def log(n=9, pipeline=TEXTURE):
    fps = f"{1000 * n / (13 + 41 * (n - 1)):.3f}"
    tags = [
        "start session=1 start_serial=14 frame_telemetry=1 scale_request=1 cut_in=1 cut_out=937",
        "measured_session id=1",
        f'summary session=1 reason=play-stop frame_telemetry=1 presented_frames={n} '
        f'elapsed_ms={13+41*(n-1)}.000 first_present_ms=13.000 timeline_delta={n} timeline_delta_abs={n} '
        f'presented_fps={fps} timeline_fps={fps} skipped_or_unpresented_frames=0 '
        'native_fps=23.976 pace_fps=23.976 fps_override=0 '
        'gui_fps_status_text="Playback: 23 fps" start_serial=14 wrapped=0 wrap_count=0 '
        'jump_to_first_count=0 restart_count=0 total_frames=937 first_presented_frame=0 '
        f'last_presented_frame={n-1} current_position={n} scale_request_start=1 scale_request_last=1 '
        f'scale_active_last=1 gpu_texture_route_scale_clamp_active=0 run_nonce={NONCE}',
        f"pace_summary session=1 first_present_ms=13.000 paced_elapsed_ms={41*(n-1)}.000 "
        "timeline_fps_after_first_present=24.390 presented_fps_after_first_present=24.390 "
        "pace_fps=23.976 first_present_catchup_frames=1",
        "gpu_summary session=1 " + " ".join(f"{k}_frames={n if k == pipeline else 0}" for k in PIPELINES),
        f"handoffs session=1 seen={n} rows={n} cols={COLUMNS}",
    ]
    size = "1808,2268" if pipeline == TEXTURE else "0,0"
    rows = [f"{i+14},{i},{i},{i},1808,2268,{size},1,{PIPELINES.index(pipeline)},1,{int(pipeline == TEXTURE)}" for i in range(n)]
    for first in range(0, n, 8):
        data = ";".join(rows[first:first+8])
        tags.append(f"handoff_batch session=1 first={first} data={data}")
    return "".join(f"[2026-12-23T00:44:57.705Z] [INFO] [0x28288] playback_smoke.{t}\r\n" for t in tags)


def dated(text, handed=None, stop=427, closed=427, start=86, kinds=None, failed=()):
    """The log with what the app adds to it: the start position 0, the Play clock from 86 ms, cut-in at the close, and when each frame
    was handed over, in microseconds. log() counts frame i at 99 + 41 i ms; by default it was handed over 2 ms before that. kinds holds the
    handoff_at_swap of each frame, all 1 by default; False writes the log of an app that does not say it. failed holds the rows whose render
    failed, and False writes the log of an app that says the kind but not that."""
    times = iter(handed or (97_000 + 41_000 * i for i in itertools.count()))
    marks = iter([] if kinds is False else kinds or itertools.repeat(1))
    renders = iter([] if kinds is False or failed is False else (int(i in failed) for i in itertools.count()))
    columns = TIMED_COLUMNS if kinds is False else KIND_COLUMNS if failed is False else RENDER_COLUMNS
    out = []
    text = text.replace(".start session=1 ", ".start session=1 position=0 ").replace(" total_frames=", " start_position=0 total_frames=")
    for line in text.replace(COLUMNS, columns).splitlines(keepends=True):
        if "handoff_batch" in line:
            head, data = line.rstrip("\r\n").split(" data=")
            line = head + " data=" + ";".join(",".join([row, "0", str(next(times)), *(str(next(more)) for more in (marks, renders)[
                :columns.count(",") - TIMED_COLUMNS.count(",")])]) for row in data.split(";")) + "\r\n"
        if "playback_smoke.handoffs " in line:
            out.append(line.split("playback_smoke.")[0] + "playback_smoke.slip_summary session=1 startup_catchup_after_first=0\r\n")
        out.append(line.replace("handoffs session=1 ", f"handoffs session=1 start_qpc_ms={start}.000 stop_qpc_ms={stop}.000 "
                                                       f"closed_qpc_ms={closed}.000 closed_cut_in=1 cut_in_moved=0 "))
    return "".join(out)


def full(text, failed=()):
    """A log() with a Play clock, with all the columns the app writes now. Its frames are handed over one after the other from the Play
    start, a microsecond apart. Those are returns of the presenter: each swap comes later, at a time of its own. failed holds the rows
    whose render failed."""
    start = int(text.split(" start_qpc_ms=", 1)[1].split(" ", 1)[0].replace(".", ""))
    out, row = [], 0
    for line in text.replace(COLUMNS, RENDER_COLUMNS).splitlines(keepends=True):
        if "handoff_batch" in line:
            head, data = line.rstrip("\r\n").split(" data=")
            rows = data.split(";")
            line = head + " data=" + ";".join(f"{text},0,{start + i},0,{int(i in failed)}" for i, text in enumerate(rows, row)) + "\r\n"
            row += len(rows)
        out.append(line)
    return "".join(out)


def retime(text, elapsed, frames=2):
    """Give a two-frame log another Play length, with every rate the app derives from it."""
    old = f"{1000 * frames / 54:.3f}"
    return (text.replace("elapsed_ms=54.000", f"elapsed_ms={elapsed}.000")
            .replace("paced_elapsed_ms=41.000", f"paced_elapsed_ms={elapsed - 13}.000")
            .replace("24.390", f"{1000 / (elapsed - 13):.3f}")
            .replace("presented_fps=" + old, f"presented_fps={1000 * frames / elapsed:.3f}")
            .replace("timeline_fps=" + old, f"timeline_fps={1000 * frames / elapsed:.3f}"))


def ended(text):
    if text.endswith("\n"):
        # The app goes on to write after the last record; a log that ends at one is cut off.
        tag = "gpu_window_swap_calls" if "playback_smoke.gpu_window_swaps " in text.splitlines()[-1] else "cpu_summary"
        text += f"[2026-12-23T00:44:57.705Z] [INFO] [0x28288] playback_smoke.{tag} session=1\r\n"
    return text


def inspect(text, **kwargs):
    raw = ended(text).encode("utf-8")
    options = dict(sha256=hashlib.sha256(raw).hexdigest(), nonce=NONCE, width=1808,
                   height=2268, pipeline=TEXTURE, engine_mode=1, pace="paced", presenter="cuda_amaze")
    return audit(raw, **{**options, **kwargs})


class PhysicalRecords(unittest.TestCase):
    def test_contradictory_full_resolution_flag_on_same_record(self):
        for sep in ("\r", "\v", "\f", "\x85", "\u2028", "\u2029"):
            broken = log().replace("cut_out=937", "cut_out=937" + sep + "scale_request=4", 1)
            with self.subTest(sep=sep), self.assertRaises(ValueError):
                inspect(broken)


def verbose(base):
    prefix = base.split("playback_smoke.", 1)[0]
    swaps = "".join(
        prefix + f"gpu_window.swap session=1 serial={i} qpc_ms={t}.000 utc=2026-12-23T00:44:57.705Z "
        f"presented_serial={s} presented_serial_valid=1 at_return=1\r\n"
        for i, (t, s) in enumerate([(100, 14), (120, 14), (150, 15), (156, 15)], 1))
    totals = (prefix + "playback_smoke.gpu_window_swaps session=1 window_active=1 telemetry_enabled=1 "
              "swaps=4 max_gap_ms=30.000 max_gap_before_serial=2 max_gap_after_serial=3 "
              "frames_presented=2 swaps_minus_frames_presented=2 head_gap_ms=20.000 tail_gap_ms=60.000 "
              "swap_fps=53.571 new_frame_swap_fps=17.241 new_frame_p95_gap_ms=66.000 "
              "superseded_before_paint=0 new_frame_swaps=2 new_frame_max_gap_ms=66.000\r\n")
    first, rest = base.split("\r\n", 1)
    return first + "\r\n" + swaps + rest + totals


def compact(n, count=None, clock=False):
    """n frames in count swaps, 1 ms apart from 100 ms on, or from 9000 ms on with a Play clock that ends 1 ms after the last swap."""
    base = log(n)
    count = n if count is None else count
    at = 9000 if clock else 100
    if clock:
        base = full(base.replace("handoffs session=1 ", f"handoffs session=1 start_qpc_ms={at + count - 13 - 41 * (n - 1)}.000 "
                                                        f"stop_qpc_ms={at + count}.000 closed_qpc_ms={at + count}.000 "))
    prefix = base.split("start session=", 1)[0]
    rows = [f"{i+1},{at+i}.000,{14+min(i, n-1)},1,1" for i in range(count)]
    tags = [f"swap_ring session=1 seen={count} rows={count} cols=serial,qpc_ms,presented_serial,valid,at_return"]
    for first in range(0, count, 8):
        tags.append(f"swap_batch session=1 first={first} data=" + ";".join(rows[first:first+8]))
    tags.append("gpu_window_swaps session=1 window_active=1 telemetry_enabled=1 "
                f"swaps={count} max_gap_ms=1.000 max_gap_before_serial=1 max_gap_after_serial=2 "
                f"frames_presented={n} swaps_minus_frames_presented={count-n} head_gap_ms={at if clock else 60}.000 tail_gap_ms=1.000 "
                f"swap_fps=1000.000 new_frame_swap_fps={n*1000/count:.3f} "
                f"new_frame_p95_gap_ms={count-n+1 if n < 20 else 1}.000 "
                f"superseded_before_paint=0 new_frame_swaps={n} new_frame_max_gap_ms={count-n+1}.000")
    return base + "".join(prefix + tag + "\r\n" for tag in tags)


class PlaybackHandoffTests(unittest.TestCase):
    def test_source_jump_timing_distinguishes_pause_and_next_swap(self):
        # Synthetic source IDs. A long gap ending at 51 is followed by a
        # normal interval to 70. No time or missing ID belongs to a repaint.
        from tools.profiling.playback_handoffs import source_jump_timing
        times = [837777, 41323, 41708, 83420, 90000]
        result = source_jump_timing([50, 51, 70, 72, 75, 79], times, 23976)
        self.assertEqual(result, dict(
            skipped_across_long_gap=5, skipped_on_next_frame=18, skipped_elsewhere=1,
            unknown_transitions=0,
            largest_jump=dict(before_source=51, after_source=70, skipped=18,
                              interval_ms=41.323, previous_interval_ms=837.777)))

    def test_source_jump_timing_never_bridges_missing_or_backward_ids(self):
        from tools.profiling.playback_handoffs import source_jump_timing
        result = source_jump_timing([9, 9, 7, -1, 80], [100000, 80000, 70000, 50000], 23976)
        self.assertEqual(result, dict(
            skipped_across_long_gap=0, skipped_on_next_frame=0, skipped_elsewhere=0,
            unknown_transitions=2, largest_jump=None))

    def test_source_jump_timing_is_bound_to_new_frames_only(self):
        # A repaint in the middle splits the raw swap gap. The new-frame
        # interval still spans two native periods at 40.002 fps. At 40 fps the rounding of the log decides.
        base = (retime(verbose(log(2)), 74)
                .replace("handoffs session=1 ", "handoffs session=1 start_qpc_ms=86.000 stop_qpc_ms=160.000 closed_qpc_ms=160.000 ")
                .replace("15,1,1,1,1808", "15,4,4,4,1808").replace("last_presented_frame=1", "last_presented_frame=4"))
        for rate, across in (("40.002", 3), ("40.000", None), ("39.998", 0)):
            with self.subTest(rate=rate):
                sample = base.replace("23.976", rate)
                info = inspect(sample, require_swap_trace=True, require_stop_clock=True)
                self.assertEqual(info["skipped_input_indices"], 3)
                detail = info["window_swap_trace"]["source_jump_timing"]
                self.assertEqual(detail["skipped_across_long_gap"], across)
                self.assertEqual(detail["skipped_on_next_frame"], None if across is None else 0)
                self.assertEqual(detail["skipped_elsewhere"], None if across is None else 3 - across)
                self.assertEqual(detail["largest_jump"], dict(
                    before_source=0, after_source=4, skipped=3, interval_ms=50, previous_interval_ms=None))

    def test_play_stop_is_separate_from_the_later_swap_summary(self):
        original = verbose(log(2))
        # Last new frame at 150 ms, repaint at 156, Play stops at 160.
        # The delayed summary arrives at 216. Its 66 ms tail is not a stall.
        sample = full(retime(original, 74)
                      .replace("handoffs session=1 ", "handoffs session=1 start_qpc_ms=86.000 stop_qpc_ms=160.000 closed_qpc_ms=160.000 "))
        info = inspect(sample, require_swap_trace=True, require_stop_clock=True)
        self.assertEqual(info["window_swap_trace"]["max_including_stop_ms"], 66)
        self.assertEqual(info["window_swap_trace"]["playback_window"], dict(
            play_to_first_swap_ms=14, last_new_frame_to_play_stop_ms=10,
            play_stop_to_summary_gate_ms=56, max_gap_ms=50, p95_gap_ms=50,
            frames_per_second=33.333, gaps_at_least_two_native_periods=0, painted_after_play_stop=0,
            longest_gap=dict(end="new_frame", before_request=14, after_request=15,
                             before_source=0, after_source=1, native_periods=1.199, occurrences=1)))
        for bad in (original, sample.replace("86.000", "87.000"),
                    sample.replace("stop_qpc_ms=160.000 ", ""),
                    sample.replace("86.000", "81.000").replace("160.000", "155.000"),
                    sample.replace("86.000", "101.000").replace("160.000", "175.000")):
            with self.subTest(bad=bad[:80]), self.assertRaises(ValueError):
                inspect(bad, require_swap_trace=True, require_stop_clock=True)

    def test_work_done_while_stopping_is_no_terminal_pause(self):
        # Last new frame at 150, a repaint at 156. Play is stopped at 161, but the app closes the session at 261.
        options = dict(require_swap_trace=True, require_stop_clock=True)
        base = (retime(verbose(log(2)), 175).replace("tail_gap_ms=60.000", "tail_gap_ms=160.000")
                .replace("gap_ms=66.000", "gap_ms=166.000").replace("new_frame_swap_fps=17.241", "new_frame_swap_fps=9.259"))
        def stopped(stop, closed="261.000"):
            return base.replace("handoffs session=1 ", f"handoffs session=1 start_qpc_ms=86.000 stop_qpc_ms={stop} closed_qpc_ms={closed} ")
        # A frame or a label can still be painted while the stop is handled (stop at 155 and 149). A frame first painted
        # after the stop (at 149) is no part of the Play window.
        for stop, tail in (("161.000", 11), ("155.000", 5), ("149.000", 49), ("261.000", 111)):
            with self.subTest(stop=stop):
                window = inspect(stopped(stop), **options)["window_swap_trace"]["playback_window"]
                self.assertEqual(window["last_new_frame_to_play_stop_ms"], tail)
                self.assertEqual(window["gaps_at_least_two_native_periods"], int(tail == 111))
                self.assertEqual(window["play_stop_to_summary_gate_ms"], 316 - float(stop))
        for stop, closed in (("86.000", "261.000"), ("262.000", "261.000"), ("161.000", "261.002"), ("161.000", "161.000")):
            with self.subTest(stop=stop, closed=closed):
                with self.assertRaisesRegex(ValueError, "inconsistent Play clock"):
                    inspect(stopped(stop, closed), **options)

    def test_both_windows_end_where_play_was_switched_off(self):
        # Every stop from 101 to the session end at 261. The frames are handed over at 98 and 139, the first is counted at 99,
        # and they are painted at 100 and 150.
        base = (retime(verbose(log(2)), 175).replace("tail_gap_ms=60.000", "tail_gap_ms=160.000")
                .replace("gap_ms=66.000", "gap_ms=166.000").replace("new_frame_swap_fps=17.241", "new_frame_swap_fps=9.259"))
        for stop in range(101, 262):
            text = dated(base, [98_000, 139_000], stop, 261, kinds=[0, 0])
            with self.subTest(stop=stop):
                result = inspect(text, require_swap_trace=True, require_stop_clock=True)
                app, span = result["presentation_window"], stop - 98
                self.assertEqual(app["window_end"], "play_stop")
                self.assertEqual(app["first_present_to_stop_ms"], span)
                # The rows date both frames, painted by the stop or not. A frame handed over after the stop moved the slider
                # after it too, so the travel up to the stop is then unknown.
                # At 139 the hand-over and the stop share a microsecond, and the log does not order them.
                both, open_ = stop > 139, stop == 139
                self.assertEqual(app["presented_fps_after_first_present"], None if open_ else round(1000 / span, 3) if both else 0)
                self.assertEqual(app["submitted_after_play_stop"], None if open_ else 0 if both else 1)
                self.assertEqual(app["timeline_fps_after_first_present"], round(1000 / (stop - 99), 3) if both else None)
                window = result["window_swap_trace"]["playback_window"]
                if stop == 150:
                    self.assertIsNone(window["painted_after_play_stop"])    # the same for the second swap
                    continue
                painted = [t for t in (100, 150) if t <= stop]
                gaps = [b - a for a, b in zip(painted, painted[1:])] + [stop - painted[-1]]
                self.assertEqual(window["painted_after_play_stop"], 2 - len(painted))
                self.assertEqual(window["last_new_frame_to_play_stop_ms"], gaps[-1])
                self.assertEqual(window["max_gap_ms"], max(gaps))
                self.assertEqual(window["frames_per_second"], round(len(painted) * 1000 / (stop - 100), 3))
        # Without a hand-over time in the rows nothing dates the window, with or without the Play clock.
        clock = base.replace("handoffs session=1 ", "handoffs session=1 start_qpc_ms=86.000 stop_qpc_ms=200.000 closed_qpc_ms=261.000 ")
        for undated, options in ((log(), {}), (clock, dict(require_swap_trace=True, require_stop_clock=True))):
            app = inspect(undated, **options)["presentation_window"]
            for figure in ("play_to_first_present_ms", "first_present_to_stop_ms", "window_end", "submitted_after_play_stop",
                           "presented_fps_after_first_present", "timeline_fps_after_first_present"):
                with self.subTest(figure=figure, clock=bool(options)):
                    self.assertIsNone(app[figure])

    def test_a_long_heavy_log_is_read_in_full(self):
        # A HEAVY arm writes about 12 to 16 KB of other records for each frame. A 25 s leg at 59.94 fps has 1500 frames.
        prefix = log().split("playback_smoke.", 1)[0]
        text = log().replace("\r\n", "\r\n" + (prefix + "playback_smoke.cpu_frame session=1 " + "x" * 16000 + "\r\n") * 1500, 1)
        self.assertEqual(inspect(text), inspect(log()))

    def test_a_declared_size_is_no_proof_of_a_drawn_image(self):
        self.assertEqual(inspect(log())["image_buffers"], "unverified")

    def test_light_ring_stop_checks_gate_and_includes_real_terminal_stall(self):
        # Two new frames at 100 and 101. The gate is 102 and Play ends at 101.9.
        base = compact(2)
        def timed(start, stop):
            return base.replace("handoffs session=1 ", f"handoffs session=1 start_qpc_ms={start} stop_qpc_ms={stop} closed_qpc_ms={stop} ")
        info = inspect(timed("47.900", "101.900"), require_swap_trace=True, require_stop_clock=True)
        window = info["window_swap_trace"]["playback_window"]
        self.assertEqual(window["last_new_frame_to_play_stop_ms"], 0.9)
        self.assertEqual(window["play_stop_to_summary_gate_ms"], 0.1)
        with self.assertRaises(ValueError):
            inspect(timed("49.000", "103.000"), require_swap_trace=True, require_stop_clock=True)
        # An actual late stop must not be discarded either.
        delayed = (timed("99.000", "153.000").replace("tail_gap_ms=1.000", "tail_gap_ms=53.000")
                   .replace("new_frame_max_gap_ms=1.000", "new_frame_max_gap_ms=53.000")
                   .replace("new_frame_p95_gap_ms=1.000", "new_frame_p95_gap_ms=53.000")
                   .replace("new_frame_swap_fps=1000.000", "new_frame_swap_fps=37.037"))
        info = inspect(delayed, require_swap_trace=True, require_stop_clock=True)
        window = info["window_swap_trace"]["playback_window"]
        self.assertEqual(window["max_gap_ms"], 52)
        self.assertEqual(window["longest_gap"], dict(
            end="play_stop", before_request=15, after_request=None,
            before_source=1, after_source=None, native_periods=1.247, occurrences=1))
        self.assertEqual(window["gaps_at_least_two_native_periods"], 0)

    def test_count_native_period_gaps_without_counting_repaints_or_summary_time(self):
        # Two unique frames at 100 and 150, repaints at 120 and 156.
        # At 40.002 fps a 50 ms interval spans two native periods, whatever the rounding of the log hides.
        for stop, count, ties in ((199, 1, 1), (200, 2, 2), (201, 2, 1)):
            elapsed = stop - 86
            text = (retime(verbose(log(2)), elapsed).replace("23.976", "40.002")
                    .replace("handoffs session=1 ", f"handoffs session=1 start_qpc_ms=86.000 stop_qpc_ms={stop}.000 closed_qpc_ms={stop}.000 "))
            with self.subTest(stop=stop):
                result = inspect(text, require_swap_trace=True, require_stop_clock=True)
                window = result["window_swap_trace"]["playback_window"]
                self.assertEqual(window["gaps_at_least_two_native_periods"], count)
                gap = window["longest_gap"]
                self.assertEqual(gap["occurrences"], ties)
                self.assertEqual(gap["end"], "new_frame" if stop <= 200 else "play_stop")
                self.assertEqual(gap["before_request"], 14 if stop <= 200 else 15)
                self.assertEqual(gap["native_periods"], 2 if stop <= 200 else 2.04)

    def test_compare_gap_before_rounding_and_use_native_rate_even_with_override(self):
        # A 50 ms gap at 39.998 fps rounds to 2.000 periods, but falls just short.
        sample = (retime(verbose(log(2)), 74).replace("fps_override=0", "fps_override=1")
                  .replace("pace_fps=23.976", "pace_fps=60.000")
                  .replace("native_fps=23.976", "native_fps=39.998")
                  .replace("handoffs session=1 ", "handoffs session=1 start_qpc_ms=86.000 stop_qpc_ms=160.000 closed_qpc_ms=160.000 "))
        result = inspect(sample, require_swap_trace=True, require_stop_clock=True)
        window = result["window_swap_trace"]["playback_window"]
        self.assertEqual(window["longest_gap"]["native_periods"], 2)
        self.assertEqual(window["gaps_at_least_two_native_periods"], 0)

    def test_an_interval_the_rounding_decides_is_neither_long_nor_short(self):
        # The input of review finding A3 of 647245b4: the clip runs at 2400049/100000 fps, logged as 24.000. The swaps return at 100.000
        # and 183.333, which is longer than two of its periods (83.3316 ms) and shorter than two periods of 24.000 fps.
        for ring in (False, True):
            text = painted([(100, 14), (183.333, 15)], ring, stop=200, gate=230).replace("23.976", "24.000")
            for moved in (False, True):
                if moved:
                    text = text.replace("15,1,1,1,1808", "15,4,4,4,1808").replace("last_presented_frame=1", "last_presented_frame=4")
                with self.subTest(ring=ring, moved=moved):
                    trace = inspect(text, require_swap_trace=True, require_stop_clock=True)["window_swap_trace"]
                    self.assertIsNone(trace["playback_window"]["gaps_at_least_two_native_periods"])
                    self.assertEqual(trace["playback_window"]["max_gap_ms"], 83.333)
                    self.assertEqual([trace["source_jump_timing"][name] for name in (
                        "skipped_across_long_gap", "skipped_on_next_frame", "skipped_elsewhere")], [None] * 3 if moved else [0] * 3)

    def test_the_skip_after_an_open_interval_has_no_group_either(self):
        from tools.profiling.playback_handoffs import source_jump_timing
        groups = ("skipped_across_long_gap", "skipped_on_next_frame", "skipped_elsewhere")
        for sources, times, expected in (([0, 1, 5], [83333, 41000], [None] * 3), ([0, 1, 5], [83333, 90000], [3, 0, 0]),
                                         ([0, 1, 2, 5], [83333, 41000, 41000], [0, 0, 2]), ([0, 1, 5], [90000, 41000], [0, 3, 0])):
            with self.subTest(sources=sources, times=times):
                result = source_jump_timing(sources, times, 24000)
                self.assertEqual([result[name] for name in groups], expected)

    def test_long_intervals_against_the_exact_rate_and_the_exact_times(self):
        # The oracle holds the unrounded rate and clock reads as fractions. The answer is the true one or None, and None only when
        # another rate and other times with the same log give the other answer.
        from fractions import Fraction
        import random
        from tools.profiling.playback_handoffs import long_frame_gap
        rng = random.Random(1185)
        half, seen = Fraction(1, 2), set()
        for _ in range(20000):
            denominator = rng.choice((1000, 1001, 100000, rng.randint(1, 200000)))
            rate = Fraction(max(1, round(rng.uniform(10, 120) * denominator)), denominator)     # frames per second
            begin = Fraction(rng.randint(0, 10**10), 10)                                        # microseconds, 0.1 us ticks
            end = begin + round(20_000_000 / rate) / Fraction(10) + Fraction(rng.randint(-120, 120), 10)
            logged, gap = int(rate * 1000 + half), int(end + half) - int(begin + half)
            got = long_frame_gap(gap, logged)
            seen.add(got)
            low = (gap - 1) * (Fraction(logged) - half) >= 2 * 10**9
            high = (gap + 1) * (Fraction(logged) + half) >= 2 * 10**9
            with self.subTest(rate=rate, begin=begin, end=end):
                self.assertIn(got, (None, (end - begin) * rate >= 2 * 10**6))
                self.assertEqual(got is None, low != high)
        self.assertEqual(seen, {True, False, None})

    def test_a_new_frame_in_the_microsecond_of_the_stop_has_no_side(self):
        # The input of review finding A1 of 71df9e86: the second swap returns at 160.0004 or 159.9997 ms, both printed as 160.000, and
        # Play stops at 160.000. The app rounds both times alike, so a swap printed one microsecond off is on a known side.
        window = ("last_new_frame_to_play_stop_ms", "max_gap_ms", "p95_gap_ms", "gaps_at_least_two_native_periods", "longest_gap",
                  "frames_per_second", "painted_after_play_stop")
        for ring in (False, True):
            for second, late in ((159.999, 0), (160, None), (160.001, 1)):
                text = painted([(100, 14), (second, 15)], ring, stop=161, gate=216).replace("stop_qpc_ms=161.000", "stop_qpc_ms=160.000")
                with self.subTest(ring=ring, second=second):
                    trace = inspect(text, require_swap_trace=True, require_stop_clock=True)["window_swap_trace"]
                    play = trace["playback_window"]
                    self.assertEqual(play["painted_after_play_stop"], late)
                    self.assertEqual((play["play_to_first_swap_ms"], play["play_stop_to_summary_gate_ms"]), (14, 56))
                    self.assertEqual(trace["max_between_frames_ms"], round(second - 100, 3))
                    if late is None:
                        self.assertEqual([play[name] for name in window], [None] * len(window))
                        self.assertIsNone(trace["source_jump_timing"])
                        self.assertEqual(trace["unknown_swap_times"], "a new frame is dated in the microsecond of the stop")
                    else:
                        self.assertEqual(play["longest_gap"]["end"], "play_stop" if late else "new_frame")
                        self.assertNotIn("unknown_swap_times", trace)

    def test_a_rate_too_small_to_print_is_no_contradiction(self):
        # The input of review finding A2 of 71df9e86: two frames in 3000 s are 0.00033 fps, which the app prints as 0.000.
        text = dated(retime(log(2), 3_000_000), [97_000, 138_000], 3_000_086, 3_000_086)
        self.assertIn("presented_fps_after_first_present=0.000", text)
        app = inspect(text, require_stop_clock=True)["presentation_window"]
        self.assertEqual((app["submitted_after_play_stop"], app["presented_fps_after_first_present"]), (0, 0))
        # 0.000 stands for less than half a thousandth. One frame in 2000 s is 0.0005 fps, which rounds either way.
        from tools.profiling.playback_handoffs import checked_fps
        self.assertEqual(checked_fps("0.000", 1, 2_000_000_001, 1), 0)
        for span in (1_999_999_000, 1_000_000_000, 41_000):
            with self.subTest(span=span), self.assertRaisesRegex(ValueError, "inconsistent reported rate"):
                checked_fps("0.000", 1, span, 1)

    def test_travel_that_repays_the_first_wait_later_is_travel(self):
        # The input of review finding A3 of 71df9e86. Source 0, then 10. The slider stood on 1 at the first count and on 11 at the stop:
        # ten frames in 19.833 s. The app adds the three frames repaid after the first count to its catch-up of one.
        text = (dated(log(2), [253_000, 19_086_000], 20_086, 20_086)
                .replace("elapsed_ms=54.000", "elapsed_ms=20000.000").replace("paced_elapsed_ms=41.000", "paced_elapsed_ms=19833.000")
                .replace("first_present_ms=13.000", "first_present_ms=167.000").replace("catchup_frames=1", "catchup_frames=4")
                .replace(" presented_fps=37.037", " presented_fps=0.100").replace(" timeline_fps=37.037", " timeline_fps=0.550")
                .replace("timeline_fps_after_first_present=24.390", "timeline_fps_after_first_present=0.353")
                .replace("presented_fps_after_first_present=24.390", "presented_fps_after_first_present=0.050")
                .replace("timeline_delta=2 ", "timeline_delta=11 ").replace("timeline_delta_abs=2 ", "timeline_delta_abs=11 ")
                .replace("skipped_or_unpresented_frames=0", "skipped_or_unpresented_frames=9")
                .replace("last_presented_frame=1 current_position=2","last_presented_frame=10 current_position=11")
                .replace("15,1,1,1,1808", "15,10,10,10,1808"))
        said = "startup_catchup_after_first=0"
        self.assertEqual(text.count(said), 1)
        for repaid, travel in ((3, round(10_000 / 19_833, 3)), (0, round(7_000 / 19_833, 3)), (4, round(11_000 / 19_833, 3)), (None, None)):
            with self.subTest(repaid=repaid):
                sample = text.replace(said, "other=0" if repaid is None else f"startup_catchup_after_first={repaid}")
                app = inspect(sample, require_stop_clock=True)["presentation_window"]
                self.assertEqual((app["timeline_fps_after_first_present"], app["first_present_catchup_frames"]), (travel, 4))
        line = next(part for part in text.splitlines(keepends=True) if said in part)
        self.assertIsNone(inspect(text.replace(line, ""), require_stop_clock=True)["presentation_window"]["timeline_fps_after_first_present"])
        for bad in (text.replace(said, "startup_catchup_after_first=5"), text.replace(line, line * 2), text.replace(said, "startup_catchup_after_first=-1")):
            with self.assertRaises(ValueError):
                inspect(bad, require_stop_clock=True)

    def test_a_hand_over_in_the_microsecond_of_the_stop_has_no_side(self):
        # The input of review finding A2 of 647245b4: the second hand-over reads 150.001 ms and the stop 150.000 ms.
        names = ("submitted_after_play_stop", "presented_fps_after_first_present", "timeline_fps_after_first_present")
        inside = [0, round(1_000_000 / 52_000, 3), round(1_000_000 / 51_000, 3)]
        for second, expected in ((149_998, inside), (149_999, inside), (150_000, [None] * 3), (150_001, [None] * 3),
                                 (150_002, [1, 0, None]), (151_000, [1, 0, None])):
            with self.subTest(second=second):
                app = inspect(dated(retime(log(2), 114), [98_000, second], 150, 200), require_stop_clock=True)["presentation_window"]
                self.assertEqual([app[name] for name in names], expected)
                self.assertEqual((app["window_end"], app["first_present_to_stop_ms"]), ("play_stop", 52))

    def test_post_stop_swap_ring_has_a_hard_capacity_and_counts_repaints(self):
        for n, count in [(2, 2), (8, 8), (9, 10), (937, 937), (937, 2048)]:
            with self.subTest(n=n, count=count):
                result = inspect(compact(n, count), require_swap_trace=True)
                self.assertEqual(result["trace_source"], "post_stop_ring")
                self.assertEqual(result["window_swap_trace"]["repaints"], count - n)
                self.assertEqual(result["window_swap_trace"]["max_including_stop_ms"], count - n + 1)
                self.assertEqual(result["kernel_execution"], "unverified")
        sample = compact(9)
        for old, new in [
            ("seen=9 rows=9 cols=serial,qpc", "seen=2049 rows=0 cols=serial,qpc"),
            ("seen=9 rows=9 cols=serial,qpc", "seen=10 rows=9 cols=serial,qpc"),
            ("serial,valid", "serial,utc"), ("swap_ring session=1", "swap_ring session=2"),
            ("swap_batch session=1 first=8", "swap_batch session=1 first=0"),
            ("9,108.000,22,1", "9,108.000,22,0"), ("9,108.000,22,1", "9,108.000,22"),
            ("9,108.000,22,1", "9,108.000,22,1;"), ("9,108.000", "8,108.000"),
            ("9,108.000,22,1,1", "9,108.000,22,1,2"), ("9,108.000,22,1,1", "9,108.000,22,1,"), ("9,108.000,22,1,1", "9,108.000,22,1"),
            ("valid,at_return", "valid"),
            ("9,108.000", "9,109.000"), ("9,108.000", "9,nan"),
        ]:
            self.assertIn(old, sample)
            with self.subTest(new=new), self.assertRaises(ValueError):
                inspect(sample.replace(old, new), require_swap_trace=True)
        mixed = verbose(log(2)).splitlines(keepends=True)[1]
        for bad in [compact(937, 2049), sample.replace("\r\n", "\r\n" + mixed, 1),
                    sample.replace("swap_batch", "absent")]:
            with self.assertRaises(ValueError):
                inspect(bad, require_swap_trace=True)

    def test_window_swap_trace_counts_repaints_and_distinguishes_stop_tail(self):
        sample = verbose(log(2))
        self.assertNotIn("window_swap_trace", inspect(sample))
        info = inspect(sample, require_swap_trace=True)
        self.assertFalse(info["timing_ids_checked"])
        self.assertEqual(info["window_swap_trace"], dict(
            swaps=4, repaints=2, max_swap_gap_ms=30, max_between_frames_ms=50,
            swap_fps=53.571, new_frame_fps_including_stop=None, between_frames_fps=None,     # the log does not say which renders failed
            p95_including_stop_ms=66, p95_between_frames_ms=50,
            last_new_frame_to_gate_ms=66, worst_interval_fps_equivalent=20,
            before_request=14, after_request=15, max_including_stop_ms=66, before_source=0, after_source=1))
        trace = inspect(painted([(100, 14), (120, 14), (150, 15), (156, 15)], False), require_swap_trace=True)["window_swap_trace"]
        self.assertEqual((trace["swap_fps"], trace["new_frame_fps_including_stop"], trace["between_frames_fps"]), (53.571, 17.241, 20))
        self.assertEqual(info["kernel_execution"], "unverified")
        self.assertEqual(info["display_swaps"], "unverified")
        changed = inspect(sample.replace("15,1,1,1,", "15,1,1,0,"), require_swap_trace=True)
        self.assertEqual(changed["window_swap_trace"]["after_source"], 0)
        self.assertEqual(changed["issue_counts"], {"substituted": 1})
        interior = sample.replace("60.000", "1.000").replace("66.000", "50.001").replace("17.241", "35.088")
        result = inspect(interior, require_swap_trace=True)["window_swap_trace"]
        self.assertEqual(result["swaps"], 4)
        self.assertEqual(result["last_new_frame_to_gate_ms"], 7)
        self.assertEqual(result["worst_interval_fps_equivalent"], 20)

    def test_stop_tail_percentile_rank_and_independent_rates(self):
        for n, expected in [(19, 11), (20, 1), (21, 1)]:
            trace = inspect(compact(n, n + 10, clock=True), require_swap_trace=True)["window_swap_trace"]
            self.assertEqual(trace["p95_including_stop_ms"], expected)
            self.assertEqual(trace["p95_between_frames_ms"], 1)
            self.assertEqual(trace["between_frames_fps"], 1000)
            self.assertEqual(trace["new_frame_fps_including_stop"], round(n * 1000 / (n + 10), 3))
        sample = verbose(log(2))
        for field, wrong in [("swap_fps=53.571", "53.580"), ("new_frame_swap_fps=17.241", "20.000"),
                             ("new_frame_p95_gap_ms=66.000", "50.000")]:
            self.assertIn(field, sample)
            for replacement in ["", "nan", "0.000", wrong]:
                changed = field.split("=")[0] + "=" + replacement if replacement else ""
                with self.subTest(field=field, changed=changed), self.assertRaises(ValueError):
                    inspect(sample.replace(field, changed).replace("  ", " "), require_swap_trace=True)

    def test_swap_evidence_must_be_complete_and_consistent(self):
        sample = verbose(log(2))
        for a, b in [
            ("serial=2 qpc", "serial=3 qpc"), ("serial=2 qpc", "serial=2 serial=2 qpc"),
            ("serial_valid=1", "serial_valid=0"), ("presented_serial=14", "presented_serial=15"),
            ("presented_serial=15", "presented_serial=21"), ("120.000", "99.000"),
            ("120.000", "nan"), ("156.000", "156"), ("swaps=4", "swaps=5"),
            ("new_frame_swaps=2", "new_frame_swaps=3"), ("frames_presented=2", "frames_presented=1"),
            ("window_active=1", "window_active=0"), ("telemetry_enabled=1", "telemetry_enabled=0"),
            ("before_paint=0", "before_paint=1"), ("before_serial=2", "before_serial=3"),
            ("after_serial=3", "after_serial=4"), ("30.000", "30.002"), ("66.000", "65.990"),
            ("swap session=1", "swap session=2"), ("gpu_window_swaps", "absent"),
        ]:
            with self.subTest(a=a, b=b), self.assertRaises(ValueError):
                inspect(sample.replace(a, b, 1), require_swap_trace=True)
        rows = sample.splitlines(keepends=True)
        for bad in [log(2), "".join(rows[:1] + rows[5:]), sample + rows[-1],
                    sample + rows[1], "".join(rows[1:2] + rows[:1] + rows[2:])]:
            with self.assertRaises(ValueError):
                inspect(bad, require_swap_trace=True)

    def test_synthetic_cpu_and_texture_do_not_award_execution(self):
        for path in ("cpu", TEXTURE):
            for n in (2, 8, 9, 16, 937):
                with self.subTest(path=path, n=n):
                    info = inspect(log(n, path), pipeline=path, presenter="none" if path == "cpu" else "cuda_amaze")
                    self.assertEqual(info["rows"], n)
                    self.assertEqual(info["issue_counts"], {})
                    self.assertEqual(info["pipeline_counts"], {path: n})
                    self.assertEqual(info["kernel_execution"], "unverified")
                    self.assertEqual(info["display_swaps"], "unverified")

    def test_cpu_observation_is_separate_from_selection_and_cache(self):
        def cpu_log(observations, mode=1):
            text = log(len(observations), "cpu").replace(COLUMNS, CPU_COLUMNS)
            for i, value in enumerate(observations):
                prefix = f"{14+i},{i},{i},{i},1808,2268,0,0,1,0,"
                text = text.replace(prefix + "1,0", prefix + f"{mode},0,{value}")
            return text

        opts = dict(pipeline="cpu", presenter="none", require_cpu_observations=True)
        for mode, kind in [(0, "bilinear"), (1, "amaze")]:
            report = inspect(cpu_log([3] + [mode+1]*8, mode), engine_mode=mode, **opts)
            self.assertEqual(report["cpu_observations"], {"cache": 1, kind: 8})
            self.assertEqual(report["issue_counts"], {})
        for value in (0, 1, 4):
            report = inspect(cpu_log([2, value, 2]), **opts)
            self.assertEqual(report["first_issue_index"],
                             {"cpu_missing" if value == 0 else "cpu_observation": 1})
        for bad in (log(2, "cpu"), cpu_log([3, 3]), cpu_log([1, 3]), cpu_log([2, 5]),
                    cpu_log([2, -1]), cpu_log([2, "2,2"]), cpu_log([2, ""])):
            with self.assertRaises(ValueError):
                inspect(bad, **opts)
        with self.assertRaises(ValueError):
            inspect(log(), require_cpu_observations=True)
        self.assertEqual(inspect(log())["cpu_observations"], {})

    def test_bad_binding_and_inconsistent_receipts_fail_closed(self):
        for options in (dict(sha256="0"*64), dict(nonce="a"*32), dict(nonce="invalid")):
            with self.assertRaises(ValueError):
                inspect(log(), **options)
        for a, b in [
            ("start session=1", "start session=2"), ("start session=1", "start session=1 session=1"),
            ("play-stop", "failed"), ("wrapped=0", "wrapped=1"), ("cut_in=1", "cut_in=0"),
            ("scale_active_last=1", "scale_active_last=2"), ("frame_telemetry=1", "frame_telemetry=0"),
            ("start_serial=14", "start_serial=19"), ("rows=9", "rows=4097"), ("seen=9", "seen=10"),
            ("first=8", "first=7"), ("first=8", "first=08"), ("serial,display", "display,serial"),
            ("cpu_frames=0", "cpu_frames=1"), ("last_presented_frame=8", "last_presented_frame=5"),
            ("data=14,", "data=18446744073709551616,"), ("data=14,", "data=14,14,"),
            ("data=14,", "data=14;"), ("data=14,", "data=-1,"), ('23 fps"', "23 fps"),
            ("first=0", "first=0 first=0"), ("[INFO]", "[ERROR]"),
        ]:
            with self.subTest(a=a, b=b), self.assertRaises(ValueError):
                inspect(log().replace(a, b, 1))
        for text in (log() + log(), log().rsplit("\r\n", 2)[0], log() + "\0", ""):
            with self.assertRaises(ValueError):
                inspect(text)

    def test_the_start_and_summary_records_must_agree_with_each_other(self):
        for old, new in (("frame_telemetry=1 presented_frames", "frame_telemetry=0 presented_frames"),
                         ("frame_telemetry=1 presented_frames", "presented_frames"), ("run_nonce", "start_position=3 run_nonce")):
            sample = log()
            self.assertIn(old, sample)
            with self.subTest(change=new), self.assertRaises(ValueError):
                inspect(sample.replace(old, new, 1))

    def test_each_submission_is_checked_including_middle_frames(self):
        good = "17,3,3,3,1808,2268,1808,2268,1,4,1,1"
        for index, value, issue in (
            (0, 16, "stale_serial"), (1, 5, "display_request"), (2, 940, "outside_cut"),
            (3, -1, "missing_source"), (3, 2, "substituted"), (4, 904, "image_size"),
            (5, 1134, "image_size"), (6, 0, "texture_size"), (7, 1134, "texture_size"),
            (11, 4, "presenter"), (11, 5, "presenter"), (11, 6, "presenter"),
            (8, 2, "scale"), (10, -1, "engine_setting"),
        ):
            fields = good.split(",")
            fields[index] = str(value)
            with self.subTest(issue=issue):
                result = inspect(log().replace(good, ",".join(fields)))
                self.assertEqual(result["issue_counts"][issue], 1)
                self.assertEqual(result["first_issue_index"][issue], 3)
        result = inspect(log().replace(good, good.replace("17,3,3,3", "17,3,3,1")))
        self.assertEqual(result["backwards_inputs"], 1)
        self.assertEqual(result["skipped_input_indices"], 2)
        held = inspect(log().replace(good, good.replace("17,3,3,3", "17,3,3,2")))
        self.assertEqual(held["repeated_inputs"], 1)

    def test_mixed_pipeline_has_no_implicit_route_credit(self):
        mixed = log().replace("cpu_frames=0", "cpu_frames=1").replace(TEXTURE+"_frames=9", TEXTURE+"_frames=8")
        mixed = mixed.replace(",1,4,1,1;", ",1,0,1,0;", 1)
        result = inspect(mixed)
        self.assertEqual(result["issue_counts"], {"pipeline": 1, "presenter": 1})
        self.assertEqual(result["first_issue_index"]["pipeline"], 0)

    def test_presenter_must_match_the_intended_device_path(self):
        for code, expected in ((1, "cuda_amaze"), (2, "cuda_amaze"), (3, "cuda_amaze"),
                               (4, "gl_amaze"), (5, "bilinear"), (7, "amaze_texture")):
            raw = log().replace(",2268,1,4,1,1", f",2268,1,4,1,{code}")
            self.assertEqual(inspect(raw, presenter=expected)["issue_counts"], {})
            if code > 3:
                self.assertEqual(inspect(raw)["issue_counts"], {"presenter": 9})
        with self.assertRaises(ValueError):
            inspect(log(), presenter="none")

    def test_startup_and_slider_travel_are_separate_from_presentation_rate(self):
        def moved(text, was, now):
            return (text.replace(f"timeline_delta={was} timeline_delta_abs={was}", f"timeline_delta={now} timeline_delta_abs={now}")
                    .replace(f"current_position={was} ", f"current_position={now} ")
                    .replace(f"timeline_fps={1000*was/341:.3f}", f"timeline_fps={1000*now/341:.3f}")
                    .replace(f"unpresented_frames={max(0, was-9)}", f"unpresented_frames={max(0, now-9)}"))
        sample = dated(moved(log(9), 9, 10)).replace(
            "timeline_fps_after_first_present=24.390", "timeline_fps_after_first_present=27.439")
        result = inspect(sample)["presentation_window"]
        # Handed over at 97 and counted at 99: the wait, the window and the presented rate run on the first, the travel on the second.
        self.assertEqual(result["play_to_first_present_ms"], 11)
        self.assertEqual(result["first_present_to_stop_ms"], 330)
        self.assertEqual(result["native_fps"], 23.976)
        self.assertEqual(result["presented_fps_after_first_present"], 24.242)
        self.assertEqual(result["timeline_fps_after_first_present"], 27.439)
        stationary = moved(sample, 10, 1).replace("27.439", "0.000")
        # The slider cannot stand on 1 when frame 8 was the last one shown. A slider that stood still is in TravelIsSignedOrUnknown.
        app = inspect(stationary)["presentation_window"]
        self.assertEqual((app["timeline_fps_after_first_present"], app.get("unknown_timeline_travel")), (None, TravelIsSignedOrUnknown.BEHIND))
        for old, new in [("pace_summary", "absent"), ("341.000", "342.000"), ("13.000", "13.001"),
                         ("23.976 fps_override", "25.000 fps_override"), ("24.390", "27.439"),
                         ("27.439", "24.390"), ("328.000", "0.000"), ("catchup_frames=1", "catchup_frames=0")]:
            self.assertIn(old, sample)
            with self.subTest(old=old), self.assertRaises(ValueError):
                inspect(sample.replace(old, new, 1))

    def test_match_play_to_the_plan_even_if_the_recorded_settings_agree(self):
        sample = log().replace("frame_telemetry=1", "frame_telemetry=1 position=0 drop_frame=1")
        sample = sample.replace("wrapped=0", "wrapped=0 start_position=0 source_start_frame=0")
        plan = ("0", "23.976", "1")
        self.assertEqual(inspect(sample, expect_play=plan)["play_settings"],
                         dict(start_frame=0, native_fps="23.976", drop_frame=True))
        self.assertNotIn("play_settings", inspect(log()))
        for old, new in ((" drop_frame=1", ""), ("drop_frame=1", "drop_frame=0"),
                         ("drop_frame=1", "drop_frame=2"), ("fps_override=0", "fps_override=1"),
                         ("23.976", "25.000"), ("pace_fps=23.976", "pace_fps=60.000"),
                         ("position=0", "position=6"), (" position=0", " position=1"),
                         (" start_position=0", ""), ("source_start_frame=0", "source_start_frame=1"),
                         ("14,0,0,0,", "14,0,0,1,")):
            self.assertIn(old, sample)
            with self.subTest(old=old, new=new), self.assertRaises(ValueError):
                inspect(sample.replace(old, new), expect_play=plan)
        for bad in (("00", "23.976", "1"), ("0", "23.9760", "1"), ("0", "23.976", "on")):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                inspect(sample, expect_play=bad)

    def test_unpaced_needs_its_own_nonce_pacing_and_matching_timing_rows(self):
        base = log(2)
        prefix = base.split("start session=", 1)[0]
        pace = f"pace_unpaced session=1 active=1 drop_frame=0 run_nonce={NONCE}"
        cols = ("i,frame,pos,t,iv,ready,uil,draw,render,queue,grab,credit,prev_end,ticks,"
                "busy,pred,max_tick_gap,adv,adv_frames,last_adv,last_tick_diff,audio_syncs")
        sample = base.replace("frame_telemetry=1", "frame_telemetry=1 drop_frame=0")
        sample = sample.replace("pace_summary", pace + "\r\n" + prefix + "pace_summary")
        sample += prefix + "present_trace_header session=1 rows=2 cols=" + cols + "\r\n"
        for i in range(2):
            sample += prefix + f"present_trace session=1 row={i},{i},2,{13+41*i}.000" + ",0"*18 + "\r\n"
        self.assertTrue(inspect(sample, pace="unpaced")["timing_ids_checked"])
        pinned = sample.replace("frame_telemetry=1", "frame_telemetry=1 position=0")
        pinned = pinned.replace("wrapped=0", "wrapped=0 start_position=0 source_start_frame=0")
        result = inspect(pinned, pace="unpaced", expect_play=("0", "23.976", "0"))
        self.assertFalse(result["play_settings"]["drop_frame"])
        with self.assertRaises(ValueError):
            inspect(pinned, pace="unpaced", expect_play=("0", "23.976", "1"))
        self.assertTrue(inspect(verbose(sample), pace="unpaced", require_swap_trace=True)["timing_ids_checked"])
        with self.assertRaises(ValueError):
            inspect(sample, pace="paced")
        with self.assertRaises(ValueError):
            inspect(base, pace="unpaced")
        for old, new in [("active=1 ", "active=0 "), ("drop_frame=0", "drop_frame=1"),
                         (pace, pace.replace(NONCE, "0"*32)), ("row=1,1,2", "row=1,0,2"),
                         ("row=0,0,2", "row=1,0,2"), ("i,frame,pos", "i,pos,frame"),
                         ("present_trace_header", "absent_header")]:
            with self.subTest(old=old), self.assertRaises(ValueError):
                inspect(sample.replace(old, new), pace="unpaced")
        with self.assertRaises(ValueError):
            inspect(sample.rsplit("\r\n", 2)[0], pace="unpaced")

    def test_format_tracks_producer(self):
        root = Path(__file__).resolve().parents[2] / "platform" / "qt"
        window = (root / "GpuDisplayWindow.cpp").read_text(encoding="utf-8")
        main = (root / "MainWindow.cpp").read_text(encoding="utf-8")
        self.assertIn("gpu_window.swap session=%1 serial=%2 qpc_ms=%3 utc=%4", window)
        self.assertIn('presented_serial=%5 presented_serial_valid=%6" )', window)
        self.assertIn('QStringLiteral( " at_return=%1" )', window)
        stop = window.split("GpuDisplayWindow::swapTelemetrySnapshot()", 1)[1].split(
            "void GpuDisplayWindow::noteRealSwap()", 1)[0]
        self.assertLess(stop.index("g_swapTelemetrySessionActive = false;"), stop.index("::summarize("))
        self.assertLess(stop.index("::summarize("), stop.index("!swapTelemetryPerEventLogEnabled()"))
        self.assertIn("&& playback_frame_handoff::requested() )", stop)
        self.assertIn("seen <= kSwapTelemetryRingCapacity ? static_cast<int>( seen ) : 0", stop)
        self.assertIn('playback_smoke.swap_ring session=%1 seen=%2 rows=%3 cols=serial,qpc_ms,presented_serial,valid,at_return"', stop)
        self.assertIn("playback_smoke.swap_batch session=%1 first=%2 data=%3", stop)
        self.assertIn("kSwapTelemetryRingCapacity = 2048", (root / "GpuDisplayWindow.h").read_text("utf-8"))
        self.assertIn("task.requestSerial = readyFrame.requestSerial;", main)
        self.assertIn("task.gpuPresentationOptions.presentationSerial = task.requestSerial;", main)
        self.assertIn("playback_smoke.gpu_window_swaps session=%1", main)
        header = (root / "PlaybackFrameHandoff.h").read_text(encoding="utf-8")
        self.assertIn('return "' + RENDER_COLUMNS + '";', header)
        self.assertIn("None = 0, CudaDirect, CudaRetained, CudaBridge, GlCompute, Bilinear, Unknown, AmazeTexture }", header)
        self.assertIn("batchSize = 8;", header)
        self.assertIn("limit = 4096;", header)
        policy = (root / "MainWindowGpuPreviewPolicy.h").read_text(encoding="utf-8")
        enum = policy.split("enum class GpuPlaybackPipelineStatus", 1)[1].split("};", 1)[0]
        self.assertEqual("".join(enum.split()), "{Cpu=0,GpuPreview,GpuReconReadback,GpuTextureReadback,GpuTextureNoReadback")


class LogsOfTheRealApp(unittest.TestCase):
    """PLAYBACK-FRAME-HANDOFF-LAND-1 r3: what the app writes is read, and the contradictions tested here are refused."""

    def refused(self, text, reason, **options):
        with self.assertRaisesRegex(ValueError, reason):
            inspect(text, **options)

    def test_a_leg_with_window_captures_closes_its_measured_play_under_another_name(self):
        for text in (log(), dated(log())):
            self.assertEqual(inspect(text.replace("reason=play-stop", "reason=visual-capture")), inspect(text))
        for reason in ("play-restart", "unknown", "visual-capture2", ""):
            with self.subTest(reason=reason):
                self.refused(log().replace("reason=play-stop", "reason=" + reason), "abnormal stop")

    def test_the_audited_play_is_the_one_the_app_calls_measured(self):
        marker = next(row for row in log().splitlines(keepends=True) if "measured_session" in row)
        for name, text in dict(
                other=log().replace(marker, marker.replace("id=1", "id=2")), missing=log().replace(marker, ""),
                twice=log().replace(marker, marker * 2), two_ids=log().replace(marker, marker.replace("id=1", "id=1 id=2")),
                hidden=log().replace("id=1", "id=1\rid=2"), early=marker + log().replace(marker, ""),
                late=log().replace(marker, "") + marker).items():
            with self.subTest(name=name), self.assertRaises(ValueError):
                inspect(text)
        self.assertEqual(inspect(verbose(log(2)), require_swap_trace=True)["rows"], 2)

    def test_a_field_name_repeated_in_other_letters_is_still_repeated(self):
        for old, new in (("scale_request=1", "scale_request=1 SCALE_REQUEST=4"), ("reason=play-stop", "reason=play-stop Reason=x"),
                         ("rows=9", "rows=9 ROWS=9")):
            with self.subTest(new=new):
                self.refused(log().replace(old, new, 1), "invalid or duplicate field")
        self.refused(verbose(log(2)).replace("new_frame_swaps=2", "new_frame_swaps=2 NEW_FRAME_SWAPS=1"),
                     "invalid or duplicate field", require_swap_trace=True)

    def test_the_source_location_qt_adds_is_no_field(self):
        where = " (C:/build (x86)/%1 playback_smoke.measured_session id=9 scale_request=4/MainWindow.cpp:25846)"
        located = "".join(row + where + "\r\n" for row in log().splitlines())
        self.assertEqual(inspect(located), inspect(log()))
        for bad in (" (MainWindow.cpp)", " (MainWindow.cpp:12) scale_request=4", " (scale_request=4)", "  (MainWindow.cpp:12)",
                    " (MainWindow.cpp:012)", " (MainWindow.cpp:12) (MainWindow.cpp:12) x"):
            with self.subTest(bad=bad):
                self.refused(log().replace("cut_out=937", "cut_out=937" + bad, 1), "invalid or duplicate field")

    def test_the_whole_run_rates_and_the_signed_travel_agree(self):
        back = dated(log()).replace("timeline_delta=9 ", "timeline_delta=-9 ")
        self.assertEqual(inspect(back)["presentation_window"], {
            **inspect(dated(log()))["presentation_window"], "timeline_fps_after_first_present": None,
            "unknown_timeline_travel": "the app put the slider back into the cut and left that out of the travel, and the log does not say when"})
        self.assertEqual(inspect(back)["presentation_window"]["timeline_fps_after_first_present"], None)
        for old, new in (("timeline_delta=9 ", "timeline_delta=-123 "), ("timeline_delta=9 ", ""), ("timeline_delta=9 ", "timeline_delta=+9 "),
                         ("presented_fps=26.393", "presented_fps=999.000"), ("timeline_fps=26.393", "timeline_fps=24.390"),
                         ("timeline_fps=26.393", "timeline_fps=0.000"), ("unpresented_frames=0", "unpresented_frames=4")):
            self.assertIn(old, log())
            with self.subTest(new=new):
                self.refused(log().replace(old, new, 1), "inconsistent")

    def test_the_swap_counters_were_reset_before_play_started(self):
        sample = retime(verbose(log(2)), 74).replace("handoffs session=1 ", "handoffs session=1 start_qpc_ms=86.000 stop_qpc_ms=160.000 closed_qpc_ms=160.000 ")
        options = dict(require_swap_trace=True, require_stop_clock=True)
        for head, good in (("20.000", True), ("14.000", True), ("13.999", True), ("13.998", False), ("1.000", False), ("0.000", False)):
            with self.subTest(verbose=head):
                text = sample.replace("head_gap_ms=20.000", "head_gap_ms=" + head)
                if good:
                    self.assertEqual(inspect(text, **options)["window_swap_trace"]["playback_window"]["play_to_first_swap_ms"], 14)
                else:
                    self.refused(text, "swap counters reset after Play", **options)
        light = compact(2).replace("handoffs session=1 ", "handoffs session=1 start_qpc_ms=47.900 stop_qpc_ms=101.900 closed_qpc_ms=101.900 ")
        inspect(light, **options)
        self.refused(light.replace("head_gap_ms=60.000", "head_gap_ms=1.000"), "swap counters reset after Play", **options)
        self.refused(light.replace("head_gap_ms=60.000 ", ""), "invalid fixed-point field", **options)

    def test_rates_and_travel_follow_exact_arithmetic(self):
        # The app rounds each printed number on its own. Exact values are rounded here the same way and must be read, and a
        # rate that is off by more than its own rounding and the clock's must not.
        from fractions import Fraction
        import random
        from tools.profiling.playback_handoffs import checked_fps
        rng = random.Random(20261225)

        def printed(value):
            units = (value * 1000 + Fraction(1, 2)).__floor__()
            return f"{units // 1000}.{units % 1000:03d}"

        for _ in range(3000):
            frames, span_ns = rng.randint(1, 4096), rng.randint(20_000_000, 60_000_000_000)
            exact = Fraction(frames * 10**9, span_ns)
            span_us = (Fraction(span_ns, 1000) + Fraction(1, 2)).__floor__()
            if exact < Fraction(1, 1000):
                continue
            self.assertEqual(checked_fps(printed(exact), frames, span_us, 1), float(printed(exact)))
            slack = Fraction(2, 1000) + 3 * exact / span_us
            with self.assertRaises(ValueError):
                checked_fps(printed(exact + slack), frames, span_us, 1)

    def test_fields_are_read_as_written_and_never_twice(self):
        import random
        rng = random.Random(1225)
        names = ["a", "b", "Ab", "aB", "x_1", "X_1", "rows", "ROWS", "seen", "q"]
        for _ in range(2000):
            chosen = [rng.choice(names) for _ in range(rng.randint(1, 5))]
            values = [rng.choice(["", "0", "-3", "1.500", '"two words"', "a,b;c", "(x:1)"]) for _ in chosen]
            tail = rng.choice(["", " (D:/a b/c.cpp:7)", " (x.h:1)"])
            line = "TAG" + "".join(f" {k}={v}" for k, v in zip(chosen, values)) + tail
            from tools.profiling.playback_handoffs import record_fields
            if len({k.lower() for k in chosen}) == len(chosen):
                self.assertEqual(record_fields(line, 3), (dict(zip(chosen, values)), len(line) - len(tail)))
            else:
                with self.assertRaises(ValueError):
                    record_fields(line, 3)


def painted(swaps, ring, stop=160, gate=216, returned=None, failed=()):
    """A Play of the frames 14 and 15 from 86 ms, with these swaps (ms, serial) and the totals the app derives from them: a swap
    is a new frame when its serial is above every one before it (GpuWindowSwapTelemetryPolicy::isNewFrameSwap). returned holds
    the at_return of each swap, all 1 by default; False writes the log of an app that does not say it. failed holds the rows whose render
    failed, and False writes the log of an app that does not say that either."""
    marks = [""] * len(swaps) if returned is False else [str(int(mark)) for mark in returned or [1] * len(swaps)]
    base = retime(log(2), stop - 86).replace(
        "handoffs session=1 ", f"handoffs session=1 start_qpc_ms=86.000 stop_qpc_ms={stop}.000 closed_qpc_ms={stop}.000 ")
    base = base if failed is False else full(base, failed)
    prefix = base.split("playback_smoke.", 1)[0]
    times = [t for t, _ in swaps]
    fresh = [t for i, (t, s) in enumerate(swaps) if all(s > old for _, old in swaps[:i])]
    gaps = [b - a for a, b in zip(times, times[1:])]
    frame_gaps = [b - a for a, b in zip(fresh, fresh[1:])] + [gate - fresh[-1]]
    at = gaps.index(max(gaps)) + 1
    totals = (f"playback_smoke.gpu_window_swaps session=1 window_active=1 telemetry_enabled=1 swaps={len(swaps)} max_gap_ms={max(gaps):.3f} "
              f"max_gap_before_serial={at} max_gap_after_serial={at + 1} frames_presented=2 swaps_minus_frames_presented={len(swaps) - 2} "
              f"head_gap_ms={times[0] - 80:.3f} tail_gap_ms={gate - times[-1]:.3f} swap_fps={1000 * len(gaps) / (times[-1] - times[0]):.3f} "
              f"new_frame_swap_fps={1000 * len(fresh) / (gate - fresh[0]):.3f} "
              f"new_frame_p95_gap_ms={sorted(frame_gaps)[(95 * len(frame_gaps) - 1) // 100]:.3f} superseded_before_paint=0 "
              f"new_frame_swaps={len(fresh)} new_frame_max_gap_ms={max(frame_gaps):.3f}")
    if ring:
        rows = [f"{i},{t:.3f},{s},1" + (mark and "," + mark) for i, ((t, s), mark) in enumerate(zip(swaps, marks), 1)]
        tags = [f"playback_smoke.swap_ring session=1 seen={len(rows)} rows={len(rows)} cols=serial,qpc_ms,presented_serial,valid"
                + ("" if returned is False else ",at_return")]
        tags += [f"playback_smoke.swap_batch session=1 first={i} data=" + ";".join(rows[i:i + 8]) for i in range(0, len(rows), 8)]
        return base + "".join(prefix + tag + "\r\n" for tag in (*tags, totals))
    first, rest = base.split("\r\n", 1)
    events = "".join(f"{prefix}gpu_window.swap session=1 serial={i} qpc_ms={t:.3f} utc=2026-12-23T00:44:57.705Z presented_serial={s} "
                     "presented_serial_valid=1" + (mark and " at_return=" + mark) + "\r\n"
                     for i, ((t, s), mark) in enumerate(zip(swaps, marks), 1))
    return first + "\r\n" + events + rest + prefix + totals + "\r\n"


class ASwapIsDatedAtItsReturnOrItsTimeIsUnknown(unittest.TestCase):
    """PLAYBACK-FRAME-HANDOFF-LAND-1 r15, finding 4 of sol's review of 8c631e11. Qt gives a later signal for its own swaps and no
    time at their return."""

    OPTIONS = dict(require_swap_trace=True, require_stop_clock=True)
    FIRST = ("play_to_first_swap_ms",)
    PLAY = ("last_new_frame_to_play_stop_ms", "max_gap_ms", "p95_gap_ms", "gaps_at_least_two_native_periods", "longest_gap",
            "frames_per_second", "painted_after_play_stop")
    FRAMES = ("source_jump_timing", "new_frame_fps_including_stop", "p95_including_stop_ms", "p95_between_frames_ms",
              "between_frames_fps", "last_new_frame_to_gate_ms", "worst_interval_fps_equivalent", "max_between_frames_ms",
              "before_request", "after_request", "max_including_stop_ms", "before_source", "after_source")
    SWAPS = ("max_swap_gap_ms", "swap_fps")

    def read(self, swaps, ring, **options):
        trace = inspect(painted(swaps, ring, **options), **self.OPTIONS)["window_swap_trace"]
        return {**trace, **trace.pop("playback_window")}

    def test_the_input_of_the_review(self):
        # Play starts at 86, the swaps return at 100 and 150, and each slot runs `late` ms after its swap. The review had 8 and 0,
        # and read 22 ms to the first swap and a largest gap of 42 ms, where 14 and 50 are true.
        for ring in (False, True):
            true = self.read([(100, 14), (150, 15)], ring)
            self.assertEqual((true["play_to_first_swap_ms"], true["max_gap_ms"]), (14, 50))
            self.assertNotIn("unknown_swap_times", true)
            for late in ((8, 0), (0, 0), (1, 1), (0, 8)):
                late_swaps = [(100 + late[0], 14), (150 + late[1], 15)]
                for returned, why in ((False, "the log does not say"), ([0, 0], "2 of 2 swaps are dated after their return")):
                    with self.subTest(ring=ring, late=late, returned=returned):
                        got = self.read(late_swaps, ring, returned=returned)
                        for name in self.FIRST + self.PLAY + self.FRAMES + self.SWAPS:
                            self.assertIsNone(got[name], name)
                        self.assertIn(why, got["unknown_swap_times"])
                        self.assertEqual((got["swaps"], got["repaints"], got["play_stop_to_summary_gate_ms"]), (2, 0, 56))

    def test_a_figure_is_the_true_one_or_unknown(self):
        # The oracle knows when each swap returned. A slot runs up to 12 ms later, before the next swap. Whatever the mix, a figure is
        # what the return times give, or it is null, and it is null only when a time it stands on is not a return time.
        import random
        rng = random.Random(1185)
        for _ in range(500):
            ring, count = rng.random() < .5, rng.randint(2, 12)
            back = [100]
            while len(back) < count:
                back.append(back[-1] + rng.randint(14, 60))
            second, stop = rng.randint(1, count - 1), back[-1] + rng.randint(13, 40)
            times = dict(stop=stop, gate=stop + rng.randint(0, 100))
            serials = [14 if i < second else 15 for i in range(count)]
            marks = [rng.random() < .7 for _ in back]
            shown = [t if mark else t + rng.randint(0, 12) for t, mark in zip(back, marks)]
            with self.subTest(ring=ring, back=back, shown=shown, marks=marks, second=second, **times):
                true = self.read(list(zip(back, serials)), ring, **times)
                got = self.read(list(zip(shown, serials)), ring, returned=marks, **times)
                for names, dated in ((self.FIRST, marks[0]), (self.PLAY + self.FRAMES, marks[0] and marks[second]), (self.SWAPS, all(marks))):
                    for name in names:
                        self.assertEqual(got[name], true[name] if dated else None, name)
                self.assertEqual("unknown_swap_times" in got, not all(marks))

    def test_a_row_and_its_swap_name_the_same_return(self):
        # Review finding A1 of 9ab80b54. The app takes one clock value at the return of the swap and writes it in the row and in the swap
        # record, rounded to 1 us in two ways. When the two differ by more, no figure stands on either.
        def log_of(first, second, swaps, ring, **options):
            text = painted(swaps, ring, **options)
            for old, new in (("86000,0,0", f"{first},1,0"), ("86001,0,0", f"{second},1,0")):
                self.assertEqual(text.count(old), 1)
                text = text.replace(old, new)
            return text
        swaps = [(100, 14), (120, 14), (150, 15)]
        for ring in (False, True):
            for first in (99_999, 100_000, 100_001):
                result = inspect(log_of(first, 150_000, swaps, ring), **self.OPTIONS)
                self.assertEqual(result["window_swap_trace"]["playback_window"]["play_to_first_swap_ms"], 14)
            for first, second in ((99_998, 150_000), (100_002, 150_000), (100_000, 149_000), (100_000, 150_002),
                                  (120_000, 150_000)):       # the last one is the time of the repaint
                with self.subTest(ring=ring, first=first, second=second):
                    told, swap = (first, 100_000) if first not in range(99_999, 100_002) else (second, 150_000)
                    with self.assertRaisesRegex(ValueError, f"the row of request {14 if swap == 100_000 else 15} says its swap returned at "
                                                            f"{told / 1000:.3f} ms, the swap record says {swap / 1000:.3f}"):
                        inspect(log_of(first, second, swaps, ring), **self.OPTIONS)
            # A swap that Qt made is no return, so the app's own swap after it is the one of the row. Without one the row is contradicted.
            inspect(log_of(120_000, 150_000, swaps, ring, returned=[0, 1, 1]), **self.OPTIONS)
            with self.assertRaisesRegex(ValueError, "the row of request 14 says its swap returned at 100.000 ms, the swap record says none"):
                inspect(log_of(100_000, 150_000, swaps, ring, returned=[0, 0, 1]), **self.OPTIONS)
            # An older log does not say which swap times are returns.
            inspect(log_of(90_000, 150_000, swaps, ring, returned=False), **self.OPTIONS)

    def test_a_return_beside_the_stop_has_no_side_in_either_record(self):
        # Review finding A1 of 1f4df782. The row and the swap record round one return on their own, so one of them can leave open on which
        # side of the stop it lies while the other does not. What one leaves open, both do. Play stops at 160.000 ms.
        for ring in (False, True):
            for swap in range(159_997, 160_005):
                for told in (swap - 1, swap, swap + 1):
                    text = painted([(100, 14), (swap / 1000, 15)], ring, stop=161, gate=216).replace("stop_qpc_ms=161.000", "stop_qpc_ms=160.000")
                    for old, new in (("86000,0,0", "100000,1,0"), ("86001,0,0", f"{told},1,0")):
                        self.assertEqual(text.count(old), 1)
                        text = text.replace(old, new)
                    with self.subTest(ring=ring, swap=swap, told=told):
                        result = inspect(text, **self.OPTIONS)
                        trace, app = result["window_swap_trace"], result["presentation_window"]
                        play = trace["playback_window"]
                        unknown = swap == 160_000 or told in (160_000, 160_001)
                        late = None if unknown else int(swap > 160_000)
                        self.assertEqual((app["submitted_after_play_stop"], play["painted_after_play_stop"]), (late, late))
                        for figure in (app["presented_fps_after_first_present"], play["frames_per_second"], play["max_gap_ms"]):
                            self.assertEqual(figure is None, unknown)
                        self.assertEqual(("unknown_handoff_times" in app, "unknown_swap_times" in trace), (unknown, unknown))

    def test_a_repaint_of_before_play_by_qt_leaves_the_figures_of_this_play_known(self):
        for ring in (False, True):
            got = self.read([(92, 13), (100, 14), (150, 15)], ring, returned=[0, 1, 1])
            self.assertEqual(got.pop("repaints_before_first_frame"), 1)
            self.assertEqual(got, self.read([(100, 14), (150, 15)], ring))

    def test_a_mark_is_there_for_every_swap_or_for_none(self):
        text = painted([(100, 14), (150, 15)], False)
        for old, new in ((" at_return=1", ""), ("at_return=1", "at_return=2"), ("at_return=1", "at_return="), ("at_return=1", "at_return=01")):
            with self.subTest(new=new), self.assertRaisesRegex(ValueError, "mark of a swap time"):
                inspect(text.replace(old, new, 1), **self.OPTIONS)

    def test_known_limit_a_thread_stopped_before_the_clock_read_moves_two_gaps_and_nothing_refuses(self):
        # Known limit, not repaired. The app can read the clock only after the swap returned, and the system can stop the thread between
        # the two. The second swap returns at 150 ms and is read 5 ms later. The swap record and the row hold that one reading, so they
        # agree, at_return is 1, and the log cannot show it.
        for ring in (False, True):
            got = {}
            for name, read in (("on time", 150), ("late", 155)):
                text = painted([(100, 14), (read, 15)], ring)
                for old, new in (("86000,0,0", "100000,1,0"), ("86001,0,0", f"{read}000,1,0")):
                    self.assertEqual(text.count(old), 1)
                    text = text.replace(old, new)
                result = inspect(text, **self.OPTIONS)
                trace = result["window_swap_trace"]
                play = trace["playback_window"]
                self.assertNotIn("unknown_swap_times", trace)
                self.assertNotIn("unknown_handoff_times", result["presentation_window"])
                got[name] = (play["max_gap_ms"], play["last_new_frame_to_play_stop_ms"], trace["max_swap_gap_ms"],
                             trace["max_between_frames_ms"], trace["last_new_frame_to_gate_ms"])
            with self.subTest(ring=ring):
                self.assertEqual(got, {"on time": (50, 10, 50, 50, 66), "late": (55, 5, 55, 55, 61)})

    def test_the_help_states_the_limit(self):
        from tools.profiling import playback_handoffs
        for part in ("MLVAPP_GPU_WINDOW_PAINT_PER_SUBMIT=0", "at_return", "unknown_swap_times"):
            self.assertIn(part, playback_handoffs.__doc__)
        # r38: what the time of a swap is, and what it is not, and where the swap ring ends.
        text = " ".join(playback_handoffs.__doc__.split())
        for part in ("right after that return, before any other work (at_return=1)", "Such a reading is never early.",
                     "the log cannot show it when it happens", "one outlier gap alone is no proof of a late frame",
                     "The ring holds 2048 swaps while the record holds 4096 frames"):
            self.assertIn(part, text)


class AHandOverTimeSaysWhichMomentItIs(unittest.TestCase):
    """PLAYBACK-FRAME-HANDOFF-LAND-1 r16, review finding A1 of 51d54655. The time is the return of the swap when the app paints at the
    submission, and the return of the presenter otherwise."""

    FIGURES = ("play_to_first_present_ms", "first_present_to_stop_ms", "window_end", "first_present_time", "presented_fps_after_first_present")

    def window(self, text):
        return inspect(text, require_stop_clock=True)["presentation_window"]

    def review(self, kinds):
        # Play starts at 87.000 and stops at 140.999. The swaps return at 99.500 and 140.500, the presenter at 100.000 and 140.900.
        moments = ((100_000, 140_900), (99_500, 140_500))
        handed = [moments[kind][i] for i, kind in enumerate(kinds or (1, 1))]
        return dated(log(2), handed, 141, 141, 87, kinds).replace("stop_qpc_ms=141.000", "stop_qpc_ms=140.999")

    def test_the_input_of_the_review(self):
        for kind, expected in ((1, [12.5, 41.499, "play_stop", "swap_return", 24.097]),
                               (0, [13, 40.999, "play_stop", "presenter_return", 24.391])):
            with self.subTest(kind=kind):
                app = self.window(self.review([kind, kind]))
                self.assertEqual([app[name] for name in self.FIGURES], expected)
                self.assertNotIn("unknown_handoff_times", app)

    def test_two_kinds_in_one_log_give_no_rate(self):
        for kinds, first in (([1, 0], [12.5, 41.499, "play_stop", "swap_return", None]),
                             ([0, 1], [13, 40.999, "play_stop", "presenter_return", None])):
            with self.subTest(kinds=kinds):
                app = self.window(self.review(kinds))
                self.assertEqual([app[name] for name in self.FIGURES], first)
                self.assertEqual(app["submitted_after_play_stop"], 0)
                self.assertEqual(app["unknown_handoff_times"],
                                 "1 of 2 hand-over times are the return of the swap, the others the return of the presenter")

    def test_a_log_that_does_not_say_the_kind_gives_no_window(self):
        app = self.window(self.review(False))
        self.assertEqual([app[name] for name in self.FIGURES], [None] * 5)
        self.assertIn("does not say", app["unknown_handoff_times"])
        for name in ("submitted_after_play_stop", "timeline_fps_after_first_present"):
            self.assertEqual(app[name], self.window(self.review([1, 1]))[name])

    def test_a_rate_is_the_one_of_its_kind_or_unknown(self):
        # The oracle holds both moments of every frame. Whatever the mix, the rate is exact for one kind or it is null.
        from fractions import Fraction
        import random
        rng = random.Random(1185)
        for _ in range(400):
            presenter = [97_000 + 41_000 * i for i in range(9)]
            swap = [t - rng.randint(1, 9_000) for t in presenter]
            kinds = [rng.randint(0, 1)] * 9 if rng.random() < .5 else [rng.randint(0, 1) for _ in range(9)]
            handed = [(presenter, swap)[kind][i] for i, kind in enumerate(kinds)]
            with self.subTest(handed=handed, kinds=kinds):
                app = self.window(dated(log(), handed, kinds=kinds))
                one = len(set(kinds)) == 1
                self.assertEqual(app["presented_fps_after_first_present"],
                                 round(float(Fraction(8 * 10**6, 427_000 - handed[0])), 3) if one else None)
                self.assertEqual("unknown_handoff_times" in app, not one)
                self.assertEqual(app["first_present_time"], ("presenter_return", "swap_return")[kinds[0]])
                self.assertEqual(app["play_to_first_present_ms"], (handed[0] - 86_000) / 1000)

    def test_every_row_says_it_in_one_digit(self):
        for bad in ("2", "", "-1", "01", "1,1"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                self.window(self.review([1, 1]).replace("99500,1", "99500," + bad))

    def test_the_help_and_the_app_say_the_same(self):
        from tools.profiling import playback_handoffs
        text = " ".join(playback_handoffs.__doc__.split())
        self.assertIn("a clock read right after the swap returned when the app paints at the submission, and right after the presenter "
                      "returned otherwise", text)
        header = (Path(__file__).resolve().parents[2] / "platform" / "qt" / "PlaybackFrameHandoff.h").read_text(encoding="utf-8")
        self.assertIn("when the swap returned if the app painted at the submission, else when the presenter returned",
                      " ".join(header.replace("//", " ").split()))


def replay(start, shown, sliders, end, counted, stop, trace=False, corrections=(0, 0), claim=None, noted=None, cut_in=1,
           heavy=(), left=None, way=None, began=None, during=()):
    """A paced CPU Play from slider position `start`, with every total the app derives from it. Frame shown[i] is counted at counted[i] ms,
    with the slider on sliders[i], and handed over 3 ms earlier. The slider is on `end` when Play stops, and the session closes 1 ms later.
    The Play clock starts at 87 ms. With trace the log also holds the timing trace, which names the slider position of every count.
    corrections says how far the app itself put the slider back into the cut, up to the first count and after it: it takes that out of
    every travel it writes. claim is another catch-up than that of this Play, and noted the same distance as slip_summary writes it, which
    is left out by default. cut_in counts from 1.
    The rest is what other records say of the slider, each left out by default. heavy: its place at each count, in the frame records of a
    HEAVY arm; None leaves that record out. left: timeline_frames_after_first, and way: timeline_advance_by_path, both of slip_summary.
    began: source_start_frame of the summary. trace can also be a list of its places. during: messages the app writes during Play."""
    def fields(text, tag, **values):
        head, line, rest = re.split(rf"(playback_smoke\.{tag} [^\r]*)", text)
        for name, value in values.items():
            line, found = re.subn(rf"( {name})=\S*", rf"\g<1>={value}", line)
            assert found == 1, (tag, name, found)
        return head + line + rest

    def rate(frames, ms):
        return f"{1000 * frames / ms:.3f}"

    n, elapsed, first = len(shown), stop + 1 - 87, counted[0] - 87
    travel, catchup, span = end - start - sum(corrections), abs(sliders[0] - start - corrections[0]), elapsed - first
    catchup = catchup if claim is None else claim
    text = dated(log(n, "cpu"), [1000 * t - 3000 for t in counted], stop, stop + 1, 87)
    assert text.count("cut_in=1 ") == 2     # at the start of Play and at the close
    text = text.replace("cut_in=1 ", f"cut_in={cut_in} ")
    if noted is not None:
        text = text.replace("slip_summary session=1 ", f"slip_summary session=1 timeline_delta_at_first_present={noted} ")
    if left is not None:
        text = text.replace("slip_summary session=1 ", f"slip_summary session=1 timeline_frames_after_first={left} ")
    if way is not None:
        text = text.replace("slip_summary session=1 ", "slip_summary session=1 timeline_advance_by_path="
                            f"drop_tick:{way}/whole_frame:0/loop_wrap:0/other:0 ")
    if began is not None:
        text = text.replace(" total_frames=", f" source_start_frame={began} total_frames=")
    for i, frame in enumerate(shown):
        text = text.replace(f"{14 + i},{i},{i},{i},1808", f"{14 + i},{frame},{frame},{frame},1808")
    text = fields(text, "start", position=start)
    text = fields(text, "summary", start_position=start, elapsed_ms=f"{elapsed}.000", first_present_ms=f"{first}.000",
                  timeline_delta=travel, timeline_delta_abs=abs(travel), presented_fps=rate(n, elapsed), timeline_fps=rate(abs(travel), elapsed),
                  skipped_or_unpresented_frames=max(0, abs(travel) - n), first_presented_frame=shown[0], last_presented_frame=shown[-1],
                  current_position=end)
    text = fields(text, "pace_summary", first_present_ms=f"{first}.000", paced_elapsed_ms=f"{span}.000", first_present_catchup_frames=catchup,
                  timeline_fps_after_first_present=rate(max(0, abs(travel) - catchup), span),
                  presented_fps_after_first_present=rate(n - 1, span))
    prefix = text.split("playback_smoke.", 1)[0]
    lines = [f"playback_smoke.frame session=1 index={i + 1} display_frame={shown[i]} position={at} serial={14 + i} scale_request=1 scale_active=1"
             for i, at in enumerate(heavy) if at is not None]
    mark = prefix + "playback_smoke.measured_session id=1\r\n"
    assert text.count(mark) == 1
    text = text.replace(mark, mark + "".join(f"{prefix}{line}\r\n" for line in [*lines, *during]))
    if trace:
        places = sliders if trace is True else trace
        tags = [f"present_trace_header session=1 rows={n} cols={TRACE_COLUMNS}"]
        tags += [f"present_trace session=1 row={i},{shown[i]},{places[i]},{counted[i] - 87}.000" + ",0" * 18 for i in range(n)]
        text += "".join(f"{prefix}playback_smoke.{tag}\r\n" for tag in tags)
    return text


class TravelIsSignedOrUnknown(unittest.TestCase):
    """PLAYBACK-FRAME-HANDOFF-LAND-1 r31, sol's blocker 2 and blocker B1 of the third key on ac106746. The app writes how far the slider was
    from the start of Play at the first count, but not on which side."""

    BEFORE = "the slider or a display number was before the start position of Play"
    CLOSED = "the slider stood before the start position of Play at the close"
    BACK = "the slider stood further on at the first count than at the close"
    CORRECTED = "the app put the slider back into the cut and left that out of the travel, and the log does not say when"
    BEHIND = "the slider stood before the last frame shown at the close"
    TWO = "the log holds two values for the slider's way up to the first count"
    HIDDEN = "cut-in is not the first frame of the clip, so two corrections by the app that cancel each other would not show"

    def window(self, *play, **options):
        result = inspect(replay(*play, **options), pipeline="cpu", presenter="none", require_stop_clock=True)
        self.assertEqual(result["issue_counts"], {})
        app = result["presentation_window"]
        why = app.get("unknown_timeline_travel")
        # These two go on with the record and the two values. EveryRecordOfTheSliderCounts reads that part.
        return app["timeline_fps_after_first_present"], next((kind for kind in (self.BEFORE, self.CLOSED) if why and why.startswith(kind + ": ")), why)

    def test_the_inputs_of_the_reviews(self):
        # Play starts on 100 and is put back to 50 during the first wait. The app itself prints 0.000 and 0.242 for these two.
        first = (100, [50, 51], [51, 52], 52, [100, 139], 159)
        second = (100, [50, 149], [51, 150], 150, [100, 4200], 4229)
        self.assertIn("timeline_delta=-48 ", replay(*first))
        self.assertIn("timeline_fps_after_first_present=0.000 ", replay(*first))
        self.assertIn("timeline_fps_after_first_present=0.242 ", replay(*second))
        for play in (first, second):
            for trace in (False, True):
                with self.subTest(play=play, trace=trace):
                    travel, why = self.window(*play, trace=trace)
                    self.assertIsNone(travel)
                    self.assertIn(why, (self.BEFORE, self.CLOSED))

    def test_a_first_frame_that_was_already_on_its_way(self):
        # Frame 100 is shown after the slider went back to 51. The next frame shown says so, or else the timing trace does.
        self.assertEqual(self.window(100, [100, 51, 150], [51, 52, 151], 151, [100, 139, 180], 199), (None, self.BEFORE))
        self.assertEqual(self.window(100, [100, 150], [51, 151], 151, [100, 139], 159, trace=True), (None, self.BEFORE))

    def test_travel_back_after_the_first_count_is_no_standstill(self):
        # Start 10, slider 30 at the first count, then put back to 20: ten frames back were read as 0.0.
        self.assertEqual(self.window(10, [10, 20], [30, 20], 20, [100, 139], 159), (None, self.BACK))
        self.assertEqual(self.window(10, [10, 20], [30, 30], 30, [100, 139], 159), (0, None))

    def test_the_travel_is_the_net_one_between_the_two_moments(self):
        # Review finding A1 of 9213c38e. The slider went 102, 101, 103: one frame net in 99 ms, whatever lay between.
        for trace in (False, True):
            with self.subTest(trace=trace):
                self.assertEqual(self.window(100, [100, 101, 102], [102, 101, 103], 103, [100, 139, 180], 199, trace=trace), (10.101, None))
                # A stop that puts the slider back on the last frame shown: from 2 to 480, not to 481.
                self.assertEqual(self.window(0, list(range(1, 481)), list(range(2, 482)), 480, [100 + 42 * i for i in range(480)], 20230,
                                             trace=trace), (round(478_000 / 20_130, 3), None))

    def test_a_frame_that_stands_in_for_a_bad_one_moves_no_slider(self):
        # Review finding A2 of 9213c38e. Source 99 is held for the damaged frame 100. That is an issue of its row; the slider went from
        # 101 to 103 in 99 ms all the same.
        for trace in (False, True):
            text = replay(100, [100, 101, 102], [101, 102, 103], 103, [100, 139, 180], 199, trace=trace)
            self.assertEqual(text.count("14,100,100,100,"), 1)
            result = inspect(text.replace("14,100,100,100,", "14,100,100,99,"), pipeline="cpu", presenter="none", require_stop_clock=True)
            with self.subTest(trace=trace):
                self.assertEqual(result["issue_counts"], {"substituted": 1})
                self.assertEqual(result["presentation_window"]["timeline_fps_after_first_present"], 20.202)
                self.assertNotIn("unknown_timeline_travel", result["presentation_window"])

    def test_a_slider_that_the_app_put_back_into_the_cut(self):
        # Review finding A1 of a336070c. Loop and a cut from 5: the slider is put from 10 to 0, the app corrects it to 5, and it stands
        # on 12 at the first count. Without the correction that is 3 before the start, and 3 past it at the close on 18.
        for trace in (False, True):
            for play, corrections in (((10, [12, 13], [12, 16], 18, [487, 540], 587), (5, 0)),
                                      ((10, [10, 13], [12, 16], 18, [487, 540], 587), (0, 5)),
                                      ((10, [12, 13], [12, 16], 18, [487, 540], 587), (-5, 0)),
                                      ((10, [12, 13], [12, 16], 18, [487, 540], 587), (20, 0))):
                with self.subTest(trace=trace, corrections=corrections):
                    self.assertEqual(self.window(*play, trace=trace, corrections=corrections), (None, self.CORRECTED))
            self.assertEqual(self.window(10, [12, 13], [12, 16], 18, [487, 540], 587, trace=trace), (60, None))

    def test_a_log_that_does_not_say_where_play_started_gives_no_travel(self):
        text = replay(100, [100, 101], [101, 102], 102, [100, 139], 159)
        options = dict(pipeline="cpu", presenter="none", require_stop_clock=True)
        self.assertEqual(inspect(text, **options)["presentation_window"]["timeline_fps_after_first_present"], 16.949)
        app = inspect(text.replace(" position=100", "").replace(" start_position=100", ""), **options)["presentation_window"]
        self.assertIsNone(app["timeline_fps_after_first_present"])
        self.assertEqual(app["unknown_timeline_travel"], "the log does not say where Play started")

    def test_the_figure_is_the_signed_travel_or_unknown(self):
        # The oracle holds the slider at every count and at the stop, and knows its travel exactly. The slider is put anywhere at any
        # moment. Each frame after the first is drawn from where the slider stood. A figure is that travel, or it is null, and it is null
        # only when the slider was before the start position, or further on at the first count than at the close, or before the last frame
        # shown, or when the app itself put it back into the cut, or could have done so unseen, or when two records disagree on its way up to
        # the first count. Every null has a reason. A catch-up that no other record contradicts is what the figure rests on.
        from fractions import Fraction
        import random
        rng = random.Random(1185)
        seen = {None: 0, self.BEFORE: 0, self.CLOSED: 0, self.BACK: 0, self.CORRECTED: 0, self.BEHIND: 0, self.TWO: 0, self.HIDDEN: 0}
        for _ in range(1500):
            start, n = rng.randint(1, 300), rng.randint(2, 9)
            at, shown, sliders, counted, time = start, [start], [], [], rng.randint(90, 4000)
            for i in range(n):
                if rng.random() < (.4 if i == 0 else .1):
                    at = rng.randint(1, 600)
                if i:
                    shown.append(sliders[-1])
                elif rng.random() < .5:
                    shown[0] = at
                at += rng.randint(1, 30 if i == 0 else 3)
                sliders.append(at)
                counted.append(time)
                time += rng.randint(20, 90)
            end, stop, trace = at, counted[-1] + rng.randint(2, 40), rng.random() < .5
            if rng.random() < .1:
                end = max(1, shown[-1] - rng.randint(0, 3))     # what stops Play puts the slider back
            corrections = rng.choice([(0, 0)] * 8 + [(7, 0), (0, 7), (-7, 0), (0, -7), (9, -4)])
            # The first frame of the cut, from 0. The app moves the slider forward only from before it, so only a later one allows two
            # corrections that cancel each other.
            low = min(start, end, *shown, *sliders) - 1 if rng.random() < .4 else 0
            if low and rng.random() < .5:
                back = rng.choice((-1, 1)) * rng.randint(1, 12)
                corrections = (back, -back)
            first = abs(sliders[0] - start - corrections[0])
            claim = first if rng.random() < .8 else max(0, first + rng.choice((-7, -1, 1, 7)))
            noted = rng.choice((None, None, first, first, first + 2))
            with self.subTest(start=start, shown=shown, sliders=sliders, counted=counted, stop=stop, trace=trace, corrections=corrections,
                              claim=claim, noted=noted, low=low):
                travel, why = self.window(start, shown, sliders, end, counted, stop, trace=trace, corrections=corrections, claim=claim,
                                          noted=noted, cut_in=low + 1)
                self.assertEqual(travel is None, bool(why))
                seen[self.TWO if why and why.startswith(self.TWO) else why] += 1
                said = [abs(sliders[0] - start)] * trace + [noted] * (noted is not None)
                if sum(corrections):
                    self.assertEqual((travel, why), (None, self.CORRECTED))
                elif any(other != claim for other in said):
                    self.assertIsNone(travel)
                    self.assertIn(f"the catch-up says {claim}, ", why)
                elif min(shown + (sliders if trace else [])) < start or end < shown[-1] or end - start < claim:
                    self.assertIsNone(travel)
                elif low and claim:
                    self.assertEqual((travel, why), (None, self.HIDDEN))
                else:
                    true = end - (start + claim)
                    self.assertEqual((travel, why), (round(float(Fraction(1000 * true, stop - counted[0])), 3), None))
                    self.assertTrue(claim != first or true == end - sliders[0] - corrections[1])
        self.assertTrue(all(count > 20 for count in seen.values()), seen)

    def test_two_corrections_that_cancel_each_other_leave_no_figure(self):
        # The slider was put 5 on and, after the first count, 5 back. It went 2 up to that count by the app's figure and 7 by its position.
        play, cut = (10, [12, 13], [17, 16], 18, [487, 540], 587), dict(cut_in=6, corrections=(5, -5))
        self.assertEqual(self.window(*play, trace=True, **cut), (None, self.TWO + ": the catch-up says 2, the timing trace says 7"))
        self.assertEqual(self.window(*play, **cut), (None, self.HIDDEN))
        # Review finding A2 of 1f4df782: cut 13 to 17, 4 on and 4 back. The slider went from 2 before the start to 3 past it, five frames in
        # 100 ms. The log is, letter for letter, that of a Play without a correction, where it went one frame.
        play = (12, [13, 14], [14, 14], 15, [487, 540], 587)
        for trace, noted in ((False, None), (False, 2), (True, None), (True, 2)):
            with self.subTest(trace=trace, noted=noted):
                options = dict(trace=trace, noted=noted, cut_in=13)
                self.assertEqual(replay(*play, corrections=(4, -4), **options), replay(*play, **options))
                self.assertEqual(self.window(*play, corrections=(4, -4), **options), (None, self.HIDDEN))
        # The app moves the slider forward only from before cut-in. No place is before the first frame of the clip.
        self.assertEqual(self.window(*play, trace=True), (10, None))
        # A slider that had not moved up to the first count has no direction to get wrong.
        self.assertEqual(self.window(12, [12, 13], [12, 14], 15, [487, 540], 587, trace=True, cut_in=12), (30, None))

    def test_every_way_to_no_figure_has_its_reason(self):
        # sol's first finding on 766dd371, and every other branch that leaves the figure out. The slider stands on 2 when Play is closed.
        good = replay(0, [0, 1], [1, 2], 2, [100, 141], 160)
        old = re.sub(r",\d+,1,0(?=[;\r])", "", good).replace(RENDER_COLUMNS, CPU_COLUMNS)
        def without(*fields):
            text = good
            for field in fields:
                self.assertEqual(text.count(field), 1, field)
                text = text.replace(field, "")
            return text
        def with_(old, new):
            self.assertEqual(good.count(old), 1, old)
            return good.replace(old, new)
        cases = {
            "the log does not say when a frame was handed over": [old],
            "the log does not say where Play started": [good.replace(" position=0", "").replace(" start_position=0", "")],
            "the log does not say where the slider stood at the close": [without(" current_position=2")],
            "the log does not say how much of the catch-up came after the first count": [
                without(" startup_catchup_after_first=0"), re.sub(r"[^\n]*slip_summary[^\n]*\n", "", good)],
            self.CORRECTED: [with_(" current_position=2", " current_position=3")],
            self.TWO + ": the catch-up says 1, the timing trace says 0": [replay(0, [0, 1], [0, 2], 2, [100, 141], 160, trace=True, claim=1)],
            self.TWO + ": the catch-up says 1, timeline_delta_at_first_present says 4": [replay(0, [0, 1], [1, 2], 2, [100, 141], 160, noted=4)],
            self.CLOSED + ": the summary says 4, Play started on 5": [replay(5, [5, 6], [6, 7], 4, [100, 141], 160)],
            self.BEFORE + ": the display number of row 1 says 4, Play started on 5": [replay(5, [4, 6], [6, 7], 7, [100, 141], 160)],
            EveryRecordOfTheSliderCounts.TWICE + ": at count 2 the frame record says 1, the timing trace says 2": [
                replay(0, [0, 1], [1, 2], 2, [100, 141], 160, trace=True, heavy=[1, 1])],
            self.BACK: [replay(5, [5, 6], [9, 7], 7, [100, 141], 160)],
            "a frame was handed over in the microsecond of the stop or the next one": [
                with_("stop_qpc_ms=160.000", "stop_qpc_ms=138.000"), with_("stop_qpc_ms=160.000", "stop_qpc_ms=137.999")],
            "a frame was handed over after the stop": [with_("stop_qpc_ms=160.000", "stop_qpc_ms=137.998")],
            "the stop is less than 2 microseconds after the first count": [
                with_("138000,", "99500,").replace("stop_qpc_ms=160.000", f"stop_qpc_ms={stop}") for stop in ("100.001", "100.000", "99.900")],
            "the log does not say where cut-in stood at the close": [without(" closed_cut_in=1")],
            "the log does not say whether cut-in moved during Play": [without(" cut_in_moved=0")],
            "cut-in moved during Play": [with_(" cut_in_moved=0", " cut_in_moved=1"), with_(" closed_cut_in=1", " closed_cut_in=7")],
            "the slider stood on cut-in at the close, where the toolbar Stop puts it": [
                replay(2, [2, 3], [3, 4], 4, [100, 141], 160).replace("cut_in=1", "cut_in=5").replace("14,2,2,2,", "14,4,4,4,")
                .replace("15,3,3,3,", "15,4,4,4,").replace("first_presented_frame=2 ", "first_presented_frame=4 ")
                .replace("last_presented_frame=3 ", "last_presented_frame=4 ")],
            self.BEHIND: [replay(0, [0, 8], [1, 9], 1, [100, 141], 160)],
            self.HIDDEN: [replay(2, [2, 3], [3, 4], 4, [100, 141], 160, cut_in=2)],
        }
        from tools.profiling import playback_handoffs
        help_ = " ".join(playback_handoffs.__doc__.split())
        options = dict(pipeline="cpu", presenter="none")
        self.assertEqual(inspect(good, **options)["presentation_window"]["timeline_fps_after_first_present"], 16.667)
        two = with_("138000,", "99500,").replace("stop_qpc_ms=160.000", "stop_qpc_ms=100.002")
        self.assertEqual(inspect(two, **options)["presentation_window"]["timeline_fps_after_first_present"], 500_000)
        for reason, texts in cases.items():
            for at, text in enumerate(texts):
                with self.subTest(reason=reason, at=at):
                    app = inspect(text, **options)["presentation_window"]
                    self.assertIsNone(app["timeline_fps_after_first_present"])
                    self.assertEqual(app["unknown_timeline_travel"], reason)
                    self.assertTrue(reason.split(":")[0] in help_, "the help does not name this reason")

    def test_the_rate_of_the_hand_overs_says_why_it_is_null_too(self):
        good = replay(0, [0, 1], [1, 2], 2, [100, 141], 160)
        old = re.sub(r",\d+,1,0(?=[;\r])", "", good).replace(RENDER_COLUMNS, CPU_COLUMNS)
        near = good.replace("stop_qpc_ms=160.000", "stop_qpc_ms=138.000")
        for text, reason in ((old, "the log does not say when a frame was handed over"),
                             (near, "a frame was handed over in the microsecond of the stop or the next one"),
                             (near.replace("138000,1,", "138000,0,"), "a frame was handed over in the microsecond of the stop or the next one; 1 of 2 "
                              "hand-over times are the return of the swap, the others the return of the presenter")):
            app = inspect(text, pipeline="cpu", presenter="none")["presentation_window"]
            with self.subTest(reason=reason):
                self.assertIsNone(app["presented_fps_after_first_present"])
                self.assertEqual(app["unknown_handoff_times"], reason)

    def test_the_help_names_every_such_case(self):
        from tools.profiling import playback_handoffs
        text = " ".join(playback_handoffs.__doc__.split())
        for part in ("unknown_timeline_travel", "The app moves the slider forward only from before cut-in",
                     "It is the net travel between the two moments", "render_input of a row is not a place of the slider",
                     "Without the frame records and the trace the figure rests on the catch-up alone"):
            self.assertIn(part, text)


class EveryRecordOfTheSliderCounts(unittest.TestCase):
    """PLAYBACK-FRAME-HANDOFF-LAND-1 r34, sol's blocker on 2bf6af92. The frame record of a HEAVY arm said that the slider was before the
    start, and the figure was given all the same. Every record that states a place of the slider counts."""

    TWICE = "the log holds two values for one place or way of the slider"
    BEFORE = TravelIsSignedOrUnknown.BEFORE
    # Start 10, first display 10, catch-up 2 and none of it repaid, close 13, 59 ms from the first count to the stop.
    PLAY = (10, [10, 12], [12, 13], 13, [100, 139], 159)

    def travel(self, *play, **said):
        result = inspect(replay(*play, **said), pipeline="cpu", presenter="none", require_stop_clock=True)
        self.assertEqual(result["issue_counts"], {})
        app = result["presentation_window"]
        return app["timeline_fps_after_first_present"], app.get("unknown_timeline_travel")

    def test_the_three_inputs_of_the_review_and_the_run_that_went_forward(self):
        before = self.BEFORE + ": the {} says 8, Play started on 10"
        for name, trace, why in (("no trace", False, before.format("frame record of count 1")),
                                 ("the trace says 12", [12, 13], self.TWICE + ": at count 1 the frame record says 8, the timing trace says 12"),
                                 ("the trace says 8", [8, 13], before.format("timing trace at count 1"))):
            with self.subTest(name=name):
                self.assertEqual(self.travel(*self.PLAY, trace=trace, heavy=[8, 13]), (None, why))
        for trace in (False, True):
            for heavy in ((), [12, 13], [12, None], [None, 13]):
                with self.subTest(trace=trace, heavy=heavy):
                    self.assertEqual(self.travel(*self.PLAY, trace=trace, heavy=heavy), (16.949, None))

    def test_every_record_that_can_contradict_the_figure_does(self):
        # Each holds the value of this Play first, which leaves the figure, and then another one.
        event = "interaction_trace event="
        good = dict(heavy=[12, 13], trace=[12, 13], noted=2, left=1, way=3, began=10,
                    during=[event + "play.toggled.end checked=1 position=10", event + "play.triggered.begin checked=1 position=10",
                            event + "play.triggered.end checked=1 position=10", event + "play.toggled.begin checked=0 position=13"])
        self.assertEqual(self.travel(*self.PLAY, **good), (16.949, None))
        way = TravelIsSignedOrUnknown.TWO
        for said, why in (
                (dict(heavy=[12, 9]), self.BEFORE + ": the frame record of count 2 says 9, Play started on 10"),
                (dict(heavy=[11, 13]), way + ": the catch-up says 2, the frame record says 1"),
                (dict(left=0), self.TWICE + ": after the first count the catch-up leaves 1, timeline_frames_after_first says 0"),
                (dict(left=2), self.TWICE + ": after the first count the catch-up leaves 1, timeline_frames_after_first says 2"),
                (dict(way=4), self.TWICE + ": from the start to the close the positions say 3, timeline_advance_by_path says 4"),
                (dict(way=-3), self.TWICE + ": from the start to the close the positions say 3, timeline_advance_by_path says -3"),
                (dict(began=9), self.TWICE + ": at the start of Play start_position says 10, source_start_frame says 9"),
                (dict(began=11), self.TWICE + ": at the start of Play start_position says 10, source_start_frame says 11"),
                *((dict(during=[f"{event}{name} checked=1 position={at}"]), f"{self.TWICE}: at the start of Play start_position says 10, {name} says {at}")
                  for name in ("play.toggled.end", "play.triggered.begin", "play.triggered.end") for at in (9, 11)),
                *((dict(during=[f"{event}play.toggled.begin checked=0 position={at}"]),
                   f"{self.TWICE}: at the close current_position says 13, play.toggled.begin says {at}") for at in (9, 12, 14))):
            with self.subTest(said=said):
                self.assertEqual(self.travel(*self.PLAY, **said), (None, why))
        both = self.travel(*self.PLAY, heavy=[12, 14], trace=True)
        self.assertEqual(both, (None, self.TWICE + ": at count 2 the frame record says 14, the timing trace says 13"))

    def test_the_line_that_switches_play_on_names_the_start(self):
        # The app writes it before the start record, in one unbroken call. Only the last one is of this Play.
        text = replay(*self.PLAY)
        line = text.split("playback_smoke.", 1)[0] + "interaction_trace event=play.toggled.begin checked={} position={}\r\n"
        for lines, why in (([(1, 10)], None), ([(1, 9)], 9), ([(1, 11)], 11), ([(1, 9), (0, 9), (1, 10)], None), ([(0, 9)], None),
                           ([(1, 9), (0, 9)], None)):
            app = inspect("".join(line.format(*said) for said in lines) + text, pipeline="cpu", presenter="none")["presentation_window"]
            with self.subTest(lines=lines):
                self.assertEqual((app["timeline_fps_after_first_present"], app.get("unknown_timeline_travel")), (16.949, None) if why is None else (
                    None, f"{self.TWICE}: at the start of Play start_position says 10, play.toggled.begin says {why}"))

    def test_the_frame_that_was_asked_for_is_a_place_too(self):
        # A row holds the number shown and the number asked for. The second is where the app stood when it asked.
        text = replay(*self.PLAY)
        self.assertEqual(text.count("14,10,10,10,"), 1)
        app = inspect(text.replace("14,10,10,10,", "14,10,8,10,"), pipeline="cpu", presenter="none")["presentation_window"]
        self.assertIsNone(app["timeline_fps_after_first_present"])
        self.assertEqual(app["unknown_timeline_travel"], self.BEFORE + ": the request of row 1 says 8, Play started on 10")

    def test_only_a_place_during_play_counts_and_only_outside_quotes(self):
        early, late = "interaction_trace event=timer_frame.idle position=8", "interaction_trace event=play.toggled.end checked=0 position=0"
        text = replay(*self.PLAY)
        prefix = text.split("playback_smoke.", 1)[0]
        for name, other in (("before Play", f"{prefix}{early}\r\n{text}"), ("after the close", f"{text}{prefix}{late}\r\n"),
                            ("in quotes", replay(*self.PLAY, during=['interaction_trace event=x.y path="a position=8 b" position=12'])),
                            ("in another word", replay(*self.PLAY, during=["interaction_trace event=x.y xposition=8 position=8x size=8"]))):
            app = inspect(other, pipeline="cpu", presenter="none")["presentation_window"]
            with self.subTest(name=name):
                self.assertEqual((app["timeline_fps_after_first_present"], app.get("unknown_timeline_travel")), (16.949, None))
        self.assertEqual(self.travel(*self.PLAY, during=[early]),
                         (None, self.BEFORE + ": position of timer_frame.idle says 8, Play started on 10"))

    def test_the_source_location_after_a_message_names_no_place(self):
        # Review finding A4 of a82b6f47: a build folder whose name looks like a field. The line itself says 101, and Play started on 100.
        play = (100, [100, 101], [101, 102], 102, [100, 140], 160)
        event = "interaction_trace event=draw_frame_ready.present_content display_frame=101 play_checked=1 position=101 hash=1234"
        for where in ("", " (C:/build position=0 !/MainWindow.cpp:45844)", " (C:/build (x86) position=0 !/MainWindow.cpp:45844)"):
            with self.subTest(where=where):
                self.assertEqual(self.travel(*play, during=[event + where]), (16.667, None))
        # What stands before the location still counts.
        told = self.travel(*play, during=[event.replace("position=101", "position=99") + " (C:/build position=101 !/MainWindow.cpp:45844)"])
        self.assertEqual(told, (None, self.BEFORE + ": position of draw_frame_ready.present_content says 99, Play started on 100"))

    def test_the_cursor_of_drop_frame_mode_is_no_place_of_the_slider(self):
        # Review finding A1 of 41b5c67f. A Play that shows every frame can leave this cursor where an earlier one put it. The line names the
        # slider too, and that place counts.
        play = (10, [10, 11], [10, 11], 12, [100, 139], 159)
        said = dict(cut_in=10, heavy=[10, 11], trace=True, noted=0, left=2, way=2, began=10)
        line = ("interaction_trace event={} where={} cut_in_before=10 cut_out_before=937 cut_in_after=10 cut_out_after=937 total_frames=937 "
                "position={} drop_pos_before=8.000")
        for name in ("play.cut_range_repaired", "play.cut_range_repair_disabled"):
            for where in ("triggered", "playbackHandling"):
                with self.subTest(name=name, where=where):
                    self.assertEqual(self.travel(*play, **said, during=[line.format(name, where, 10)]), (33.898, None))
                    self.assertEqual(self.travel(*play, **said, during=[line.format(name, where, 8)]),
                                     (None, f"{self.BEFORE}: position of {name} says 8, Play started on 10"))

    def test_a_record_that_holds_no_place_is_refused(self):
        text = replay(*self.PLAY, heavy=[12, 13], way=3, left=1)
        for old, new in ((" position=12 ", " position=x "), (" position=12 ", " position=-1 "), (" position=12 ", " position= "),
                         ("drop_tick:3/", "drop_tick:x/"), ("/other:0", ""), ("timeline_frames_after_first=1", "timeline_frames_after_first=-1")):
            self.assertEqual(text.count(old), 1)
            with self.subTest(new=new), self.assertRaises(ValueError):
                inspect(text.replace(old, new), pipeline="cpu", presenter="none")

    def test_each_record_shifted_dropped_or_doubled(self):
        # The oracle knows the Play and what each record says, by moment, as the log was made from it. Its rule: a place before the start, or
        # one moment with two values, leaves no figure. It uses no code of the reader.
        from fractions import Fraction
        import random
        rng = random.Random(1185)
        seen = dict.fromkeys(("figure", "before", "twice", "refused", "other"), 0)
        event = "interaction_trace event="
        for _ in range(2000):
            start, n = rng.randint(5, 300), rng.randint(2, 6)
            at, shown, sliders, counted, time = start, [start], [], [], rng.randint(90, 900)
            for i in range(n):
                if i:
                    shown.append(sliders[-1])
                at += rng.randint(1, 9) if rng.random() < .97 else -rng.randint(1, 9)
                sliders.append(at)
                counted.append(time)
                time += rng.randint(20, 90)
            end, stop = at, counted[-1] + rng.randint(4, 40)
            size = abs(sliders[0] - start)
            # What each record says of this Play. None: the log does not hold it.
            said = dict(heavy=list(sliders), trace=list(sliders), noted=size, left=max(0, abs(end - start) - size), way=end - start, began=start,
                        opened=start, closing=end, passing=rng.choice(sliders))
            for name in said:
                if rng.random() < .4:
                    said[name] = None
            name, how = rng.choice(list(said)), rng.choice(("as it was", "shifted", "shifted", "dropped", "doubled"))
            if said[name] is not None and how == "shifted":
                by = rng.choice((-1, 1)) * rng.randint(1, 12)
                if isinstance(said[name], list):
                    said[name][rng.randrange(n)] += by
                else:
                    said[name] += by
            elif how == "dropped" and name == "heavy" and said[name]:
                said[name][rng.randrange(n)] = None
            elif how == "dropped":
                said[name] = None
            values = [value for key, one in said.items() if key != "way" for value in (one if isinstance(one, list) else [one])]
            if any(value is not None and value < 0 for value in values):
                continue        # only the way has a sign in the log
            during = [event + f"{name} checked={on} position={said[key]}" for key, name, on in (
                ("opened", "play.toggled.end", 1), ("closing", "play.toggled.begin", 0), ("passing", "timer_frame.draw", 1)) if said[key] is not None]
            text = replay(start, shown, sliders, end, counted, stop, claim=size, trace=said["trace"] or False, heavy=said["heavy"] or (),
                          during=during, **{key: said[key] for key in ("noted", "left", "way", "began")})
            refused = False
            if how == "doubled":
                record = {"heavy": "playback_smoke.frame ", "noted": "slip_summary ", "left": "slip_summary ", "way": "slip_summary ",
                          "began": "playback_smoke.summary ", "trace": "present_trace session", "opened": "play.toggled.end ",
                          "closing": "play.toggled.begin ", "passing": "timer_frame.draw "}[name]
                lines = text.splitlines(keepends=True)
                found = [i for i, line in enumerate(lines) if record in line]
                if found:
                    lines.insert(found[0], lines[found[0]])
                    text, refused = "".join(lines), name not in ("opened", "closing", "passing")

            stated = [("start", start), ("close", end)]
            stated += [(moment, said[key]) for key, moment in (("began", "start"), ("opened", "start"), ("closing", "close"))]
            stated += [(("count", i), value) for key in ("heavy", "trace") for i, value in enumerate(said[key] or ())]
            stated += [("way to count 0", size), ("way to count 0", said["noted"]), ("way", end - start), ("way", said["way"])]
            stated += [("way to count 0", abs(value - start)) for moment, value in stated if moment == ("count", 0) and value is not None]
            stated += [("way left", max(0, abs(end - start) - size)), ("way left", said["left"])]
            by_moment = {}
            for moment, value in stated:
                if value is not None:
                    by_moment.setdefault(moment, set()).add(value)
            twice = any(len(both) > 1 for both in by_moment.values())
            places = [value for moment, value in stated if value is not None and "way" not in moment]
            before = min([*places, *shown, start if said["passing"] is None else said["passing"]]) < start
            with self.subTest(play=(start, shown, sliders, end, counted, stop), said=said, how=how, name=name):
                if refused:
                    seen["refused"] += 1
                    with self.assertRaises(ValueError):
                        inspect(text, pipeline="cpu", presenter="none")
                    continue
                app = inspect(text, pipeline="cpu", presenter="none")["presentation_window"]
                travel, why = app["timeline_fps_after_first_present"], app.get("unknown_timeline_travel")
                self.assertEqual(travel is None, bool(why))
                if before or twice:
                    seen["before" if before else "twice"] += 1
                    self.assertIsNone(travel)
                    if not twice:
                        self.assertIn(" says ", why)
                        self.assertIn(f", Play started on {start}", why)
                elif end - start < size or end < shown[-1]:
                    seen["other"] += 1
                    self.assertIsNone(travel)
                else:
                    seen["figure"] += 1
                    self.assertEqual((travel, why), (round(float(Fraction(1000 * (end - start - size), stop - counted[0])), 3), None))
        self.assertTrue(all(count > 20 for count in seen.values()), seen)

    def test_the_help_names_the_records(self):
        from tools.profiling import playback_handoffs
        text = " ".join(playback_handoffs.__doc__.split())
        for part in (self.TWICE, "the frame records of a HEAVY arm", "source_start_frame", "timeline_advance_by_path", "timeline_frames_after_first",
                     "This reader does not choose between them"):
            self.assertIn(part, text)


class ANonceInAnotherLetterCaseIsAnotherRun(unittest.TestCase):
    """PLAYBACK-FRAME-HANDOFF-LAND-1 r31, sol's blocker 1 on ac106746. The app keeps the letter case of MLVAPP_RUN_NONCE."""

    LOWER = "0123456789abcdef" * 2

    def unpaced(self):
        start = replay(0, [0, 1], [1, 2], 2, [100, 141], 160, trace=True).replace(".start session=1 ", ".start session=1 drop_frame=0 ")
        prefix = start.split("playback_smoke.", 1)[0]
        return start.replace(prefix + "playback_smoke.pace_summary ", f"{prefix}playback_smoke.pace_unpaced session=1 active=1 drop_frame=0 "
                             f"run_nonce={NONCE}\r\n{prefix}playback_smoke.pace_summary ").replace(NONCE, self.LOWER)

    def read(self, text, pace, nonce):
        return inspect(text, pace=pace, nonce=nonce, pipeline="cpu", presenter="none", require_stop_clock=True)

    def test_the_summary_of_a_paced_and_of_an_unpaced_run(self):
        paced = replay(0, [0, 1], [1, 2], 2, [100, 141], 160).replace(NONCE, self.LOWER)
        for text, pace in ((paced, "paced"), (self.unpaced(), "unpaced")):
            self.assertEqual(self.read(text, pace, self.LOWER)["rows"], 2)
            self.assertEqual(self.read(text.replace(self.LOWER, self.LOWER.upper()), pace, self.LOWER.upper())["rows"], 2)
            record = "summary" if pace == "paced" else "pace_unpaced"
            for asked in (self.LOWER.upper(), self.LOWER.replace("f", "F", 1)):
                with self.subTest(pace=pace, asked=asked), self.assertRaisesRegex(
                        ValueError, f"^(wrong run|unpaced binding): run_nonce of playback_smoke.{record} is '{self.LOWER}', expected '{asked}'$"):
                    self.read(text, pace, asked)
            missing = text.replace(" run_nonce=" + self.LOWER, "")
            with self.subTest(pace=pace, missing=True), self.assertRaisesRegex(
                    ValueError, f"run_nonce of playback_smoke.{record} is missing, expected '{self.LOWER}'"):
                self.read(missing, pace, self.LOWER)

    def test_each_of_the_two_records_of_an_unpaced_run(self):
        text = self.unpaced()
        for record, why in (("summary", "wrong run"), ("pace_unpaced", "unpaced binding")):
            other = "".join(line.replace(self.LOWER, self.LOWER.upper()) if f"playback_smoke.{record} " in line else line
                            for line in text.splitlines(keepends=True))
            self.assertNotEqual(other, text)
            with self.subTest(record=record), self.assertRaisesRegex(ValueError, why):
                self.read(other, "unpaced", self.LOWER)

    def test_a_field_after_the_nonce_is_no_line_of_the_app(self):
        # Pass 20 on e5497ffd, A5. The app writes the nonce last in both records. A source location behind it is no field.
        text = self.unpaced()
        for record, why in (("summary", "wrong run"), ("pace_unpaced", "unpaced binding")):
            def with_tail(tail):
                return "".join(line.replace("\r\n", tail + "\r\n") if f"playback_smoke.{record} " in line else line
                               for line in text.splitlines(keepends=True))
            self.assertEqual(self.read(with_tail(" (C:/a b/MainWindow.cpp:40713)"), "unpaced", self.LOWER)["rows"], 2)
            for tail in (" unrelated=1", " unrelated=", " unrelated=1 (C:/a b/MainWindow.cpp:40713)"):
                with self.subTest(record=record, tail=tail), self.assertRaisesRegex(
                        ValueError, f"^{why}: run_nonce is not the last field of playback_smoke.{record}"):
                    self.read(with_tail(tail), "unpaced", self.LOWER)


class ARenderThatFailedIsNoDelivery(unittest.TestCase):
    """PLAYBACK-FRAME-HANDOFF-LAND-1 r25, blocker of sol's review of a20384cd. The app shows black for a frame whose render failed and
    hands it over like any other. Its row says so."""

    SWAPS = dict(require_swap_trace=True, require_stop_clock=True)

    def command(self, text):
        """(exit code, printed report) of the reader as it is started by hand, with no option beyond the required ones."""
        from tools.profiling import playback_handoffs
        raw = ended(text).encode("utf-8")
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "run.log"
            path.write_bytes(raw)
            arguments = ["playback_handoffs", str(path), "--sha256", hashlib.sha256(raw).hexdigest(), "--nonce", NONCE, "--width", "1808",
                         "--height", "2268", "--engine-mode", "1", "--pace", "paced", "--presenter", "cuda_amaze", "--pipeline", TEXTURE]
            out = io.StringIO()
            with mock.patch.object(sys, "argv", arguments), contextlib.redirect_stdout(out):
                code = playback_handoffs.main()
        return code, json.loads(out.getvalue())

    def test_the_input_of_the_review(self):
        # Nine frames from 97 ms to the stop at 427 ms. One failed at the first, a middle or the last frame, or two in one run.
        for failed in ([0], [4], [8], [0, 8], [3, 4]):
            with self.subTest(failed=failed):
                code, result = self.command(dated(log(), failed=failed))
                self.assertEqual(code, 1)
                self.assertEqual(result["issue_counts"], {"render_failed": len(failed)})
                self.assertEqual(result["first_issue_index"], {"render_failed": failed[0]})
                self.assertEqual((result["render_failed_frames"], result["rows"]), (failed, 9))
                self.assertEqual(result["presentation_window"]["presented_fps_after_first_present"], round((8 - len(failed)) * 1000 / 330, 3))
                self.assertEqual(result["presentation_window"]["submitted_after_play_stop"], 0)

    def test_nine_good_frames_read_as_before(self):
        code, result = self.command(dated(log()))
        self.assertEqual((code, result["issue_counts"], result["render_failed_frames"]), (0, {}, []))
        self.assertEqual(result["presentation_window"]["presented_fps_after_first_present"], 24.242)
        self.assertNotIn("unknown_render_status", result)

    def test_the_frame_is_named_and_not_its_row(self):
        text = dated(log(), failed=[8]).replace("22,8,8,8,", "22,20,20,20,").replace("last_presented_frame=8", "last_presented_frame=20")
        result = inspect(text)
        self.assertEqual((result["render_failed_frames"], result["first_issue_index"]), ([20], {"render_failed": 8}))

    def test_a_log_that_does_not_say_it_is_no_clean_bill(self):
        clock = "handoffs session=1 start_qpc_ms=86.000 stop_qpc_ms=427.000 closed_qpc_ms=427.000 "
        plain = log().replace("handoffs session=1 ", clock)
        cpu = "\r\n".join(line.replace(";", ",0;") + ",0" if "handoff_batch" in line else line for line in plain.split("\r\n"))
        for name, text in dict(kinds=dated(log(), failed=False), times=dated(log(), kinds=False), plain=plain,
                               cpu=cpu.replace(COLUMNS, CPU_COLUMNS)).items():
            with self.subTest(name=name):
                code, result = self.command(text)
                self.assertEqual((code, result["issue_counts"]), (0, {}))      # as for every other column an older log lacks
                self.assertIsNone(result["render_failed_frames"])
                self.assertIn("does not say", result["unknown_render_status"])
                self.assertIsNone(result["presentation_window"]["presented_fps_after_first_present"])
        old, new = (inspect(dated(log(), failed=failed))["presentation_window"] for failed in (False, ()))
        self.assertEqual({**new, "presented_fps_after_first_present": None}, old)
        for ring in (False, True):
            old, new = (inspect(painted([(100, 14), (150, 15)], ring, failed=failed), **self.SWAPS)["window_swap_trace"] for failed in (False, ()))
            for trace, rates in ((old, [None] * 3), (new, [17.241, 20, 33.333])):
                self.assertEqual([trace.pop("new_frame_fps_including_stop"), trace.pop("between_frames_fps"),
                                  trace["playback_window"].pop("frames_per_second")], rates)
            self.assertEqual(old, new)

    def test_the_rates_count_the_good_frames_whatever_failed(self):
        # The oracle counts the good frames itself. Everything that is no rate of delivered frames stays what it is without a failure.
        from fractions import Fraction
        import random
        rng = random.Random(1185)
        def rate(frames, us):
            return round(float(Fraction(max(0, frames) * 10**6, us)), 3)
        for _ in range(300):
            failed = [i for i in range(9) if rng.random() < rng.choice((.1, .5, 1))]
            handed = sorted(rng.sample(range(97_000, 427_000, 3), 9))
            stop = rng.randint(handed[0] // 1000 + 1, 427)
            if any(stop * 1000 <= t <= stop * 1000 + 1 for t in handed):
                continue
            with self.subTest(failed=failed, handed=handed, stop=stop):
                app, clean = (inspect(dated(log(), handed, stop, failed=bad), require_stop_clock=True)["presentation_window"] for bad in (failed, ()))
                good = sum(t <= stop * 1000 and i not in failed for i, t in enumerate(handed))
                self.assertEqual(app["presented_fps_after_first_present"], rate(good - 1, stop * 1000 - handed[0]))
                self.assertEqual({**clean, "presented_fps_after_first_present": app["presented_fps_after_first_present"]}, app)
        for failed in ((), (0,), (1,), (0, 1)):
            for ring in (False, True):
                for early in ([], [(92, 13)]):
                    for stop in (130, 160):
                        with self.subTest(failed=failed, ring=ring, early=early, stop=stop):
                            trace, clean = (inspect(painted([*early, (100, 14), (150, 15)], ring, 160, failed=bad).replace(
                                "stop_qpc_ms=160.000", f"stop_qpc_ms={stop}.000"), **self.SWAPS)["window_swap_trace"] for bad in (failed, ()))
                            by_stop = sum(i not in failed for i in range(1 if stop == 130 else 2))
                            rates = [rate(2 - len(failed), 116_000), rate(1 - len(failed), 50_000), rate(by_stop, (stop - 100) * 1000)]
                            for got in (trace, clean):
                                got["rates"] = [got.pop("new_frame_fps_including_stop"), got.pop("between_frames_fps"),
                                                got["playback_window"].pop("frames_per_second")]
                            self.assertEqual(trace.pop("rates"), rates)
                            clean.pop("rates")
                            self.assertEqual(trace, clean)

    def test_a_frame_that_the_app_calls_unreadable_is_no_delivery(self):
        # Review finding A2 of 41b5c67f. The app does not count such a frame as a failed render, and shows it black when no other can stand in.
        def bad(*frames):
            return [f"interaction_trace event=playback.bad_frame frame={frame} reason=decode_failed substitute=-1" for frame in frames]

        play, options = (10, [10, 11], [10, 11], 12, [100, 139], 159), dict(pipeline="cpu", presenter="none")
        clean = inspect(replay(*play), **options)
        self.assertEqual((clean["issue_counts"], clean["presentation_window"]["presented_fps_after_first_present"]), ({}, 16.129))
        text = replay(*play)
        prefix = text.split("playback_smoke.", 1)[0]
        # The app names a frame once, maybe before Play. With its trace on it also says when it closed the clip before this one.
        opened = f"{prefix}{self.FREE}\r\n"
        before = opened + "".join(f"{prefix}{line}\r\n" for line in bad(10, 11)) + text
        for name, log_text, frames, index in (("both", opened + replay(*play, during=bad(10, 11)), 2, 0),
                                              ("one", opened + replay(*play, during=bad(11)), 1, 1), ("before Play", before, 2, 0)):
            with self.subTest(name=name):
                result = inspect(log_text, **options)
                self.assertEqual((result["issue_counts"], result["first_issue_index"]), ({"known_unreadable": frames}, {"known_unreadable": index}))
                self.assertIsNone(result["render_failed_frames"])
                self.assertEqual(result["unknown_render_status"],
                                 f"the app called frame {10 + index} unreadable, and its row says that its render did not fail")
                window = result["presentation_window"]
                self.assertIsNone(window["presented_fps_after_first_present"])
                self.assertEqual({**window, "presented_fps_after_first_present": 16.129}, clean["presentation_window"])
        # Another frame, and one that the app found after the close, say nothing of these rows.
        for name, log_text in (("another frame", replay(*play, during=bad(12, 110))), ("after the close", f"{text}{prefix}{bad(10)[0]}\r\n")):
            with self.subTest(name=name):
                self.assertEqual(inspect(log_text, **options), clean)
        # A row that already says it is counted once, as before.
        marked = text.replace(",97000,1,0;", ",97000,1,1;")
        self.assertNotEqual(marked, text)
        failed = inspect(marked, **options)
        self.assertEqual((failed["issue_counts"], failed["render_failed_frames"]), ({"render_failed": 1}, [10]))
        self.assertEqual(inspect(marked.replace(f"{prefix}playback_smoke.summary ", f"{prefix}{bad(10)[0]}\r\n{prefix}playback_smoke.summary "),
                                 **options), failed)

    def test_the_swap_rates_do_not_count_an_unreadable_frame_either(self):
        for ring in (False, True):
            text = painted([(100, 14), (150, 15)], ring)
            clean = inspect(text, **self.SWAPS)
            prefix = text.split("playback_smoke.", 1)[0]
            line = prefix + "interaction_trace event=playback.bad_frame frame=1 reason=block_lost substitute=-1\r\n"
            result = inspect(f"{prefix}{self.FREE}\r\n{line}{text}", **self.SWAPS)
            with self.subTest(ring=ring):
                self.assertEqual(result["issue_counts"], {"known_unreadable": 1})
                trace = result["window_swap_trace"]
                self.assertEqual([trace["new_frame_fps_including_stop"], trace["between_frames_fps"], trace["playback_window"]["frames_per_second"]],
                                 [None] * 3)
                self.assertEqual(trace["max_between_frames_ms"], clean["window_swap_trace"]["max_between_frames_ms"])

    RATES = ("new_frame_fps_including_stop", "between_frames_fps")

    def told(self, ring, before=(), during=(), after=(), row=0):
        """The report of sol's Play (13.514 submitted fps, 18.182 between the swaps) with these messages before it, in it and after it."""
        text = painted([(100, 14), (155, 15)], ring)
        prefix = text.split("playback_smoke.", 1)[0]
        lines = {name: "".join(f"{prefix}{line}\r\n" for line in part) for name, part in dict(before=before, during=during, after=after).items()}
        mark = f"{prefix}playback_smoke.summary "
        self.assertEqual(text.count(mark), 1)
        return inspect(lines["before"] + text.replace(mark, lines["during"] + mark) + lines["after"], **self.SWAPS)

    def rates(self, result):
        trace = result["window_swap_trace"]
        return [result["presentation_window"]["presented_fps_after_first_present"], *(trace[name] for name in self.RATES),
                trace["playback_window"]["frames_per_second"]]

    BAD = "interaction_trace event=playback.bad_frame frame={} reason=block_lost substitute=1"
    FREE = "interaction_trace event=clip_lifecycle.free reason=open_clip generation=7"
    SAMPLE = "interaction_trace event=look_assist.dynamic.sample_complete keyframes=2 open_generation={} inputs_sha256=0"
    PLAY = "interaction_trace event=play.triggered.end checked=1 open_generation={} play_raw=1"
    WHERE = " (C:/build open_generation=2 !/MainWindow.cpp:28801)"

    def test_a_report_of_another_clip_is_no_finding_of_this_play(self):
        # Blocker 1 of sol's review of 60cff145: clip B is on frame 0, then clip A plays, and its frame 0 was read well.
        for ring in (False, True):
            clean = self.told(ring)
            self.assertEqual((clean["issue_counts"], self.rates(clean)[0], self.rates(clean)[2]), ({}, 13.514, 18.182))
            with self.subTest(ring=ring, report="before Play, and the log names no clip"):
                result = self.told(ring, before=[self.BAD.format(0)])
                self.assertEqual((result["issue_counts"], self.rates(result)), ({}, self.rates(clean)))
                self.assertEqual(result.pop("unplaced_unreadable_frames"), [0])
                self.assertEqual(result, clean)
            for name, before, during in (("its clip was closed before Play", [self.FREE, self.BAD.format(0), self.FREE], []),
                                         ("a clip was opened after it", [self.SAMPLE.format(4), self.BAD.format(0)], [self.PLAY.format(5)])):
                with self.subTest(ring=ring, report=name):
                    result = self.told(ring, before, during)
                    result.pop("unplaced_unreadable_frames", None)
                    self.assertEqual(result, clean)

    def test_a_report_during_play_that_names_no_clip_leaves_the_rates_open_and_says_why(self):
        # The other input of the same blocker. Whose frame it was is unknown, so it is no known unreadable frame of this Play.
        for ring in (False, True):
            clean = self.told(ring)
            for name, before, during in (("nothing names a clip", [], [self.BAD.format(0)]),
                                         ("the clip changed during Play", [self.FREE], [self.FREE, self.BAD.format(0)]),
                                         ("it changed after the report", [self.FREE], [self.BAD.format(0), self.FREE]),
                                         ("the next named clip is another one", [], [self.PLAY.format(5), self.BAD.format(0), self.SAMPLE.format(6)])):
                with self.subTest(ring=ring, report=name):
                    result = self.told(ring, before, during)
                    self.assertEqual((result["issue_counts"], result["first_issue_index"], result["render_failed_frames"]), ({}, {}, None))
                    self.assertEqual(self.rates(result), [None] * 4)
                    self.assertEqual(result["unknown_render_status"],
                                     "the app called frame 0 unreadable, and that report cannot be placed: the log does not say of which clip")
                    for name in ("max_swap_gap_ms", "max_between_frames_ms", "swap_fps"):
                        self.assertEqual(result["window_swap_trace"][name], clean["window_swap_trace"][name])

    def test_a_report_of_this_clip_still_counts(self):
        bad = self.BAD.format(0)
        for ring in (False, True):
            for name, before, during in (("before Play, by the trace", [self.FREE, self.FREE, bad], []), ("during Play, by the trace", [self.FREE], [bad]),
                                         ("the first clip of the app", [bad], [self.PLAY.format(1)]),
                                         ("the clip that was named before it", [self.SAMPLE.format(5), bad], [self.PLAY.format(5)]),
                                         ("a sample during Play names it", [self.SAMPLE.format(5), bad], [self.SAMPLE.format(5)]),
                                         ("during Play, between two names", [], [self.PLAY.format(5), bad, self.SAMPLE.format(5)]),
                                         # Review finding A4 of a82b6f47: the folder of the build is no second name.
                                         ("a build folder that looks like a name", [], [bad, self.SAMPLE.format(1) + self.WHERE])):
                with self.subTest(ring=ring, report=name):
                    result = self.told(ring, before, during)
                    self.assertEqual((result["issue_counts"], result["first_issue_index"]), ({"known_unreadable": 1}, {"known_unreadable": 0}))
                    self.assertEqual(self.rates(result), [None] * 4)
                    self.assertEqual(result["unknown_render_status"], "the app called frame 0 unreadable, and its row says that its render did not fail")

    def test_a_report_is_bound_as_an_app_that_knows_its_clip_would_bind_it(self):
        """Random runs of an app that opens clips, names some of them and reports frame 0. The oracle goes through every way to open clips
        that fits the lines. A report is of this Play's clip when it is so in all of them. With the trace on, the app writes each change,
        so there is one way only. In every second run each line ends with a source location, which must change nothing."""
        import random
        rng = random.Random(1185)
        seen = set()
        for run in range(600):
            trace, clip, play = rng.random() < .4, 1, rng.randint(0, 5)
            lines, items = ([], []), []                             # items: (kind, the clip that was open)
            if trace:
                lines[0].append(self.FREE)
            for step in range(8):
                if step == play:
                    items.append(("play", clip))
                    if rng.random() < .5:
                        lines[1].append(self.PLAY.format(clip))
                        items[-1] = ("named play", clip)
                act = rng.choice(("open", "name", "bad", "bad", "none"))
                part = lines[step >= play]
                if act == "open" and (step < play or rng.random() < .4):
                    clip += 1
                    part += [self.FREE] * trace
                elif act in ("name", "bad"):
                    part.append((self.SAMPLE if act == "name" else self.BAD.replace("{}", "0")).format(clip))
                    items.append((act, clip))
            items.append(("close", clip))
            truth = [open_clip for _, open_clip in items]
            named = [i for i, (kind, _) in enumerate(items) if kind.startswith("name")]
            top = max([1, *(truth[i] for i in named)]) + 1
            worlds = [truth] if trace else [world for world in itertools.combinations_with_replacement(range(1, top + 1), len(items))
                                            if all(world[i] == truth[i] for i in named)]
            at = next(i for i, (kind, _) in enumerate(items) if kind.endswith("play"))
            changed = all(world[-1] != world[at] for world in worlds)
            known = withheld = False
            for i, (kind, _) in enumerate(items):
                if kind == "bad":
                    own = all(world[i] == world[at] for world in worlds)
                    known = known or own and not changed
                    withheld = withheld or (own and changed if i < at else changed or not own)
            result = self.told(rng.random() < .5, *([line + self.WHERE * (run % 2) for line in part] for part in lines))
            with self.subTest(trace=trace, lines=lines, located=run % 2):
                self.assertEqual(result["issue_counts"], {"known_unreadable": 1} if known else {})
                self.assertEqual(result["render_failed_frames"], None if known or withheld else [])
                self.assertEqual("of which clip" in result.get("unknown_render_status", ""), withheld and not known)
            seen.add((trace, known, withheld))
        # Both kinds in one run need a clip that the log ties to some reports only, which the trace never does.
        self.assertEqual(seen, {(trace, known, withheld) for trace in (False, True) for known in (False, True) for withheld in (False, True)}
                         - {(True, True, True)})

    def test_every_row_says_it_in_one_digit(self):
        good = dated(log(2), [97_000, 138_000], 140, 140)
        self.assertEqual(inspect(good)["render_failed_frames"], [])
        for bad in ("2", "", "-1", "01", "0,0", "x"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                inspect(good.replace("97000,1,0", "97000,1," + bad))

    def test_the_help_states_it(self):
        from tools.profiling import playback_handoffs
        text = " ".join(playback_handoffs.__doc__.split())
        for part in ("render_failed_frames names the frame", "unknown_render_status gives the reason", "That is not a run without failures",
                     "Such a row is the issue known_unreadable"):
            self.assertIn(part, text)


class ARepaintOfTheFrameFromBeforePlay(unittest.TestCase):
    """PLAYBACK-FRAME-HANDOFF-LAND-1 r13, review finding A4. Play starts with the paused frame (13) still in the window, and its
    serials begin at 14."""

    OPTIONS = dict(require_swap_trace=True, require_stop_clock=True)

    def swaps_of(self, swaps, ring, **times):
        return inspect(painted(swaps, ring, **times), **self.OPTIONS)["window_swap_trace"]

    def test_it_is_left_out_of_the_counts_and_the_join(self):
        for ring in (False, True):
            with self.subTest(ring=ring):
                trace = self.swaps_of([(92, 13), (100, 14), (150, 15)], ring)
                self.assertEqual(trace.pop("repaints_before_first_frame"), 1)
                self.assertEqual(trace, self.swaps_of([(100, 14), (150, 15)], ring))
                self.assertEqual((trace["swaps"], trace["repaints"], trace["playback_window"]["play_to_first_swap_ms"]), (2, 0, 14))

    def test_every_figure_is_the_one_of_the_play_alone(self):
        import random
        rng = random.Random(1185)
        for _ in range(400):
            ring, stop = rng.random() < .5, rng.randint(180, 300)
            early = sorted(rng.sample(range(86, 120), rng.randint(1, 9)))
            serials = sorted(rng.choices((11, 13), k=len(early)))
            later = sorted(rng.sample(range(121, stop), rng.randint(2, 20)))
            second = rng.randint(1, len(later) - 1)
            play = [(t, 14 if i < second else 15) for i, t in enumerate(later)]
            times = dict(stop=stop, gate=stop + rng.randint(0, 300))
            with self.subTest(early=early, play=play, **times):
                trace = self.swaps_of([*zip(early, serials), *play], ring, **times)
                self.assertEqual(trace.pop("repaints_before_first_frame"), len(early))
                self.assertEqual(trace, self.swaps_of(play, ring, **times))

    def test_everything_else_is_still_refused(self):
        good = [(92, 13), (100, 14), (150, 15)]
        for ring in (False, True):
            text = painted(good, ring)
            for name, bad in dict(
                    repainted_later=painted([(92, 13), (100, 14), (120, 13), (150, 15)], ring),
                    only_later=painted([(100, 14), (120, 13), (150, 15)], ring),
                    older_after_newer=painted([(90, 13), (92, 12), (100, 14), (150, 15)], ring),
                    a_frame_nobody_submitted=painted([(100, 14), (120, 16), (150, 17)], ring),
                    not_below_the_floor=text.replace("start_serial=14", "start_serial=13"),
                    a_frame_missing=painted([(92, 13), (100, 14), (150, 14)], ring),
                    count_without_it=text.replace("new_frame_swaps=3", "new_frame_swaps=2"),
                    count_of_none=painted(good[1:], ring).replace("new_frame_swaps=2", "new_frame_swaps=3"),
                    totals_of_the_play_alone=text.replace("swaps=3 ", "swaps=2 "),
                    before_play=painted([(85, 13), (100, 14), (150, 15)], ring)).items():
                with self.subTest(name=name, ring=ring), self.assertRaises(ValueError):
                    inspect(bad, **self.OPTIONS)

    def test_a_stale_row_of_this_play_is_still_an_issue_and_still_joined(self):
        for ring in (False, True):
            result = inspect(painted([(100, 14), (150, 15)], ring).replace("start_serial=14", "start_serial=15"), **self.OPTIONS)
            self.assertEqual(result["issue_counts"], {"stale_serial": 1})
            self.assertEqual(result["window_swap_trace"], self.swaps_of([(100, 14), (150, 15)], ring))


class RecordsThatCannotHoldTogether(unittest.TestCase):
    """PLAYBACK-FRAME-HANDOFF-LAND-1 r7: a log whose records contradict each other, or that cannot date a figure."""

    OPTIONS = dict(require_swap_trace=True, require_stop_clock=True)

    def captured(self, stop, reason="visual-capture"):
        # New frames at 100 and 150, a repaint at 156, the session closes at 261.
        return (retime(verbose(log(2)), 175).replace("tail_gap_ms=60.000", "tail_gap_ms=160.000")
                .replace("gap_ms=66.000", "gap_ms=166.000").replace("new_frame_swap_fps=17.241", "new_frame_swap_fps=9.259")
                .replace("reason=play-stop", "reason=" + reason)
                .replace("handoffs session=1 ", f"handoffs session=1 start_qpc_ms=86.000 stop_qpc_ms={stop} closed_qpc_ms=261.000 "))

    def test_a_session_that_closed_for_window_captures_has_no_earlier_stop(self):
        window = inspect(self.captured("261.000"), **self.OPTIONS)["window_swap_trace"]["playback_window"]
        self.assertEqual((window["last_new_frame_to_play_stop_ms"], window["painted_after_play_stop"]), (111, 0))
        for stop in ("149.000", "200.000", "260.999"):
            with self.subTest(stop=stop), self.assertRaisesRegex(ValueError, "window captures has no Play stop"):
                inspect(self.captured(stop), **self.OPTIONS)

    def test_a_scale_clamp_that_is_off_requested_no_scale(self):
        field = "gpu_texture_route_scale_clamp_active=0"
        asked = field + " gpu_texture_route_scale_clamp_requested_scale="
        self.assertEqual(inspect(log().replace(field, asked + "0")), inspect(log()))
        for scale in ("1", "4", ""):
            with self.subTest(scale=scale), self.assertRaisesRegex(ValueError, "scale or telemetry"):
                inspect(log().replace(field, asked + scale))

    def test_the_swap_summary_and_its_events_name_the_same_times(self):
        sample = verbose(log(2))
        same = "2026-12-23T00:44:57.705Z"
        def named(first, last):
            return sample.replace("superseded_before_paint=0", f"first_swap_utc={first} last_swap_utc={last} superseded_before_paint=0")
        self.assertEqual(inspect(named(same, same), require_swap_trace=True), inspect(sample, require_swap_trace=True))
        other = "2026-12-20T00:00:00.000Z"
        for first, last in ((other, same), (same, other), ("", same), (same, "2026-12-23T00:44:57.706Z")):
            with self.subTest(first=first, last=last), self.assertRaisesRegex(ValueError, "name different times"):
                inspect(named(first, last), require_swap_trace=True)

    def test_a_tag_inside_a_quoted_path_is_no_record(self):
        import random
        from tools.profiling.playback_handoffs import TAGS
        rng = random.Random(1225)
        names = [f"playback_smoke.{tag}" for tag in (*TAGS, "swap_ring", "swap_batch", "gpu_window_swaps")]
        names += ["gpu_window.swap", "interaction_trace event=play_gate.reserved"]
        parts = ["C:/! Evidence", "a b", "x=1", "(y)", "[INFO]", "session=2", " ", "playback_smoke."]
        for swaps in (False, True):
            sample = verbose(log(2)) if swaps else log()
            prefix = sample.split("playback_smoke.", 1)[0]
            expected = inspect(sample, require_swap_trace=swaps)
            for _ in range(200):
                path = "/".join(rng.choice(parts + names) for _ in range(rng.randint(1, 4))) + "/" + rng.choice(names) + " proof"
                shot = prefix + f'interaction_trace event=gui_smoke.window_screenshot ok=1 path="{path}"\r\n'
                rows = sample.splitlines(keepends=True)
                rows.insert(rng.randint(0, len(rows)), shot)
                with self.subTest(path=path, swaps=swaps):
                    self.assertEqual(inspect("".join(rows), require_swap_trace=swaps), expected)
        # The same inside a quoted field of a record that is read.
        quoted = log().replace('"Playback: 23 fps"', '"C:/a playback_smoke.summary proof"')
        self.assertEqual(inspect(quoted), inspect(log()))
        # A record at the start of its message is still refused when it is framed wrongly or followed by another.
        for bad in (log().replace("[INFO]", "[WARN]", 1), log().replace("cut_out=937", "cut_out=937 playback_smoke.summary", 1)):
            with self.assertRaises(ValueError):
                inspect(bad)


if __name__ == "__main__":
    unittest.main()
