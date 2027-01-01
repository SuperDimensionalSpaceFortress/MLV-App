"""LOOK-ASSIST-CLIP-OPEN-GUI-BLOCK-1: the comparator that proves the analysis landed on the same look."""
import contextlib
import hashlib
import importlib.util
import io
import itertools
import json
import os
import random
import re
import tempfile
import unittest

_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
_SPEC = importlib.util.spec_from_file_location(
    "compare_look_assist_apply", os.path.join(_ROOT, "tools", "profiling", "compare_look_assist_apply.py")
)
compare = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(compare)


def line(stamp, thread, event, body):
    return "[2026-11-05T10:39:%sZ] [INFO] [%s] interaction_trace event=%s %s" % (stamp, thread, event, body)


def result(post_walk_ran="1", surface_search="not-run", final_temp="5808", last_serial="2", next_serial="4"):
    return (
        "analysis=raw scene=night median=32.000 preset_exp=0 preset_temp_delta=-192 preset_tint_delta=8 "
        "final_temp=%s final_tint=8 frame=0 last_serial=%s last_frame=0 next_serial=%s post_walk_ran=%s "
        "post_walk_branch=cleanup surface_search=%s flavor=cinematic"
    ) % (final_temp, last_serial, next_serial, post_walk_ran, surface_search)


def post_balance(post_temp_delta="768"):
    return "valid=1 warning=none balance_r=31.000 post_temp_delta=%s post_tint_delta=39 final_temp_delta=-192" % post_temp_delta


def visual(enabled="1", temperature="5808", gpu="1"):
    return (
        "look_assist_enabled=%s look_assist_diagnostics_valid=1 look_assist_scene=night exposure=0 contrast=34 pivot=43 "
        "shadows=22 highlights=-28 vibrance=7 temperature=%s tint=8 raw_black=20470 raw_white=16200 chroma_smooth=0 "
        "dual_iso_mode=1 dual_iso_interp=0 dual_iso_alias_map=0 dual_iso_fullres=1 "
        "scale_request=1 quality_mode=4 receipt_supplied=0 "
        "gpu16_preview_active=%s look_assist_flavor=cinematic"
    ) % (enabled, temperature, gpu)


def arm(thread="0xdcb8", stamp_offset=0, result_line=None, post_line=None, visual_line=None, play_first=False, meter_line=None):
    """A whole log. stamp_offset moves every timestamp."""
    s = lambda n: "%06.3f" % (n + stamp_offset)
    lines = []
    if play_first:
        lines.append(line(s(0), thread, "play.toggled.begin", "checked=1 position=0"))
    lines += [
        line(s(1), thread, "look_assist.toggle.frame_ready_apply", "baseline_valid=1 analysis_frame=0"),
        line(s(2), thread, "look_assist.display_meter", meter_line or "samples=1 robust_median=1.0 frame=0"),
        line(s(3), thread, "look_assist.window_lit_interior", "would_reclassify=0 reason=dim-patch surface_search=not-run"),
        line(s(4), thread, "look_assist.apply.auto_wb", "valid=1 candidate_temp=5040 final_temp_delta=-192"),
        line(s(5), thread, "look_assist.apply.color_balance", "source=processed balance_r=36.000"),
        line(s(6), thread, "look_assist.apply.post_balance", post_line or post_balance()),
        line(s(7), thread, "look_assist.apply.result", result_line or result()),
        line(s(8), thread, "look_assist.toggle.end", "checked=1 scene=night"),
        line(s(9), thread, "gui_smoke.look_assist_settle", "enabled=1 diagnostics_valid=1 wait_ms=3333"),
        line(s(10), thread, "gui_smoke.visual_state", visual_line or visual()),
    ]
    if not play_first:
        lines.append(line(s(11), thread, "play.toggled.begin", "checked=1 position=0"))
    return "\n".join(lines) + "\n"


class CompareLookAssistApply(unittest.TestCase):
    def test_same_analysis_on_another_thread_and_time_is_identical(self):
        report = compare.run(arm(), arm(thread="0x1234", stamp_offset=20))
        self.assertEqual(report["verdict"], "identical", report)

    def test_excluded_serials_do_not_decide(self):
        report = compare.run(arm(), arm(result_line=result(last_serial="3", next_serial="9")))
        self.assertEqual(report["verdict"], "identical", report)

    def test_a_changed_final_temperature_differs(self):
        report = compare.run(arm(), arm(result_line=result(final_temp="5809")))
        self.assertEqual(report["verdict"], "differs")
        self.assertTrue(any("final_temp" in d for d in report["differences"]), report)

    def test_a_visual_state_look_field_differs_but_a_route_field_does_not(self):
        self.assertEqual(compare.run(arm(), arm(visual_line=visual(temperature="5900")))["verdict"], "differs")
        self.assertEqual(compare.run(arm(), arm(visual_line=visual(gpu="0")))["verdict"], "identical")

    def test_a_missing_event_line_differs(self):
        kept = [l for l in arm().splitlines() if "look_assist.display_meter" not in l]
        report = compare.run(arm(), "\n".join(kept))
        self.assertEqual(report["verdict"], "differs")
        self.assertTrue(any("display_meter" in d for d in report["differences"]), report)

    def test_the_display_meter_above_video_white_field_is_read_and_compared(self):
        # LOOK-ASSIST-UNDEREXPOSED-DAYLIGHT-AUTO-EXPOSURE-1 r4 (Grok G4a): both display_meter lines print
        # above_video_white, the clip share the median-one lift's 0.002 gate reads. An arm on the other side of the gate
        # must read as a different analysis, by name, and the 10-decimal value is parsed whole.
        meter = "samples=3 robust_median=1.0 robust_p95=21.0 robust_p99=27.0 above_video_white=%s frame=0"
        rows = compare.parse_log(arm(meter_line=meter % "0.0020000000"))
        fields = [f for _n, _s, event, f in rows if event == "look_assist.display_meter"]
        self.assertEqual(fields[0]["above_video_white"], "0.0020000000")
        self.assertEqual(compare.run(arm(meter_line=meter % "0.0020000000"), arm(meter_line=meter % "0.0020000000"))["verdict"], "identical")
        report = compare.run(arm(meter_line=meter % "0.0020000000"), arm(meter_line=meter % "0.0020000396"))
        self.assertEqual(report["verdict"], "differs")
        self.assertTrue(any("display_meter[0].above_video_white" in d for d in report["differences"]), report)

    def test_doctored_log_with_the_walk_skipped_goes_red(self):
        # The refinement deleted: no walk, no post delta, and a different final temperature.
        doctored = arm(
            result_line=result(post_walk_ran="0", final_temp="5040"),
            post_line=post_balance(post_temp_delta="0"),
        )
        report = compare.run(arm(), doctored, require_walk=True)
        self.assertEqual(report["verdict"], "differs")
        self.assertTrue(any("post_walk_ran=0" in f for f in report["failures"]), report)
        self.assertTrue(any("final_temp" in d for d in report["differences"]), report)
        self.assertTrue(any("post_temp_delta" in d for d in report["differences"]), report)

    def test_require_walk_fails_when_both_arms_agree_without_a_walk(self):
        same = arm(result_line=result(post_walk_ran="0"))
        self.assertEqual(compare.run(same, same)["verdict"], "identical")
        self.assertEqual(compare.run(same, same, require_walk=True)["verdict"], "differs")

    def test_require_surface_search_needs_a_converged_search(self):
        searched = arm(result_line=result(surface_search="converged"))
        self.assertEqual(compare.run(searched, searched, require_surface_search=True)["verdict"], "identical")
        self.assertEqual(compare.run(arm(), arm(), require_surface_search=True)["verdict"], "differs")

    def test_look_assist_off_fails_closed(self):
        off = arm(visual_line=visual(enabled="0"))
        report = compare.run(off, off)
        self.assertEqual(report["verdict"], "differs")
        self.assertTrue(any("look_assist_enabled=0" in f for f in report["failures"]), report)

    def test_an_arm_with_no_analysis_fails_closed(self):
        self.assertEqual(compare.run("", "")["verdict"], "differs")

    def test_adversary_a3_an_empty_result_and_an_invalid_state_fail_closed(self):
        log = (
            "[2026-11-05T10:39:01.000Z] [INFO] [0x1] interaction_trace event=look_assist.apply.result\n"
            "[2026-11-05T10:39:02.000Z] [INFO] [0x1] interaction_trace event=gui_smoke.visual_state "
            "look_assist_enabled=1 look_assist_diagnostics_valid=0\n"
        )
        report = compare.run(log, log)
        self.assertEqual(report["verdict"], "differs")
        self.assertTrue(any("has no final_temp" in f for f in report["failures"]), report)
        self.assertTrue(any("look_assist_diagnostics_valid=0" in f for f in report["failures"]), report)
        self.assertTrue(any("has no temperature" in f for f in report["failures"]), report)

    def test_adversary_a4_events_of_different_types_exchanged_differ(self):
        lines = arm().splitlines()
        post = next(i for i, l in enumerate(lines) if "look_assist.apply.post_balance" in l)
        res = next(i for i, l in enumerate(lines) if "look_assist.apply.result" in l)
        lines[post], lines[res] = lines[res], lines[post]
        report = compare.run(arm(), "\n".join(lines) + "\n", require_walk=True)
        self.assertEqual(report["verdict"], "differs")
        self.assertTrue(any(d.startswith("event order:") for d in report["differences"]), report)

    def test_play_before_the_analysis_landed_fails(self):
        report = compare.run(arm(), arm(play_first=True))
        self.assertEqual(report["verdict"], "differs")
        self.assertTrue(any("comes before the analysis landed" in f for f in report["failures"]), report)

    def test_adversary_a2_a_play_before_toggle_end_fails_even_after_the_result_line(self):
        # The toggle route lands at toggle.end: setReceipt and the refresh come after apply.result.
        lines = [l for l in arm().splitlines() if "play.toggled.begin" not in l]
        at = next(i for i, l in enumerate(lines) if "look_assist.toggle.end" in l)
        lines.insert(at, line("07.500", "0xdcb8", "play.toggled.begin", "checked=1 position=0"))
        report = compare.run(arm(), "\n".join(lines) + "\n")
        self.assertEqual(report["verdict"], "differs")
        self.assertTrue(any("comes before the analysis landed" in f for f in report["failures"]), report)

    def test_adversary_a2_a_finished_clip_load_analysis_does_not_land_a_later_toggle(self):
        load = line("00.100", "0xdcb8", "look_assist.setSliders.frame_ready_apply", "analysis_frame=0")
        load_result = line("00.200", "0xdcb8", "look_assist.apply.result", result())
        lines = [l for l in arm().splitlines() if "play.toggled.begin" not in l]
        at = next(i for i, l in enumerate(lines) if "look_assist.apply.result" in l)
        lines.insert(at + 1, line("07.500", "0xdcb8", "play.toggled.begin", "checked=1 position=0"))
        failure = compare.play_after_landing_failure(compare.parse_log("\n".join([load, load_result] + lines) + "\n"), "arm")
        self.assertIn("comes before the analysis landed", failure or "")

    def test_adversary_a3_a_finished_analysis_does_not_land_a_later_clip_load_one(self):
        earlier = [
            line("00.010", "0x1", "look_assist.apply.result", result()),
            line("00.020", "0x1", "look_assist.setSliders.frame_ready_apply", "analysis_frame=0"),
            line("00.030", "0x1", "play.toggled.begin", "checked=1"),
        ]
        log = "\n".join(earlier) + "\n" + arm()
        report = compare.run(log, log)
        self.assertEqual(report["verdict"], "differs")
        self.assertTrue(any("comes before the analysis landed" in f for f in report["failures"]), report)

    def test_adversary_a2_every_analysis_in_a_log_must_cover_what_the_arm_requires(self):
        walk = arm(result_line=result(post_walk_ran="0")) + arm(stamp_offset=20)
        self.assertEqual(compare.run(walk, walk, require_walk=True)["verdict"], "differs")
        search = arm(result_line=result(surface_search="not-run")) + arm(stamp_offset=20, result_line=result(surface_search="converged"))
        self.assertEqual(compare.run(search, search, require_surface_search=True)["verdict"], "differs")

    def test_adversary_a2_an_analysis_that_started_and_wrote_no_result_fails(self):
        searched = arm(result_line=result(surface_search="converged"))
        for start in ("look_assist.toggle.frame_ready_apply", "look_assist.setSliders.frame_ready_apply"):
            unfinished = searched + line("12.000", "0xdcb8", start, "baseline_valid=1 analysis_frame=0") + "\n"
            report = compare.run(searched, unfinished, require_walk=True, require_surface_search=True)
            self.assertEqual(report["verdict"], "differs", start)
            self.assertTrue(any("wrote no result" in f for f in report["failures"]), report)

    def test_r3_adversary_a1_an_earlier_surplus_result_does_not_finish_a_later_analysis(self):
        # r3 pass on 0ad5d324, A1: the started/finished count was global, so a result before the first start made the
        # counts equal and the final, unfinished analysis read as identical.
        control = line("00.000", "0x1", "look_assist.apply.result", result()) + "\n" + arm()
        for start in ("look_assist.toggle.frame_ready_apply", "look_assist.setSliders.frame_ready_apply"):
            with self.subTest(start):
                treatment = control + line("12.000", "0x1", start, "analysis_frame=0") + "\n"
                report = compare.run(control, treatment, require_walk=True)
                self.assertEqual(report["verdict"], "differs", report)
                self.assertTrue(any("wrote no result" in f for f in report["failures"]), report)

    def test_r3_adversary_a1_an_analysis_superseded_before_its_result_fails(self):
        # Two starts and two results, but the first start never got its own: the second analysis wrote both.
        log = arm().replace(
            line("01.000", "0xdcb8", "look_assist.toggle.frame_ready_apply", "baseline_valid=1 analysis_frame=0"),
            line("00.500", "0xdcb8", "look_assist.setSliders.frame_ready_apply", "analysis_frame=0") + "\n"
            + line("01.000", "0xdcb8", "look_assist.toggle.frame_ready_apply", "baseline_valid=1 analysis_frame=0"))
        log += line("12.000", "0xdcb8", "look_assist.apply.result", result()) + "\n"
        self.assertIn("look_assist.setSliders.frame_ready_apply", log)
        failures = compare.requirement_failures(compare.parse_log(log), "arm")
        self.assertTrue(any("wrote no result" in f for f in failures), failures)

    def test_r3_adversary_a1_sibling_a_later_play_before_a_later_analysis_landed_fails(self):
        # The landing check returned at the first Play, so a Play after a later, unlanded analysis was never judged.
        later = (line("12.000", "0xdcb8", "play.toggled.begin", "checked=0 position=0") + "\n"
                 + line("13.000", "0xdcb8", "look_assist.setSliders.frame_ready_apply", "analysis_frame=0") + "\n"
                 + line("14.000", "0xdcb8", "play.toggled.begin", "checked=1 position=0") + "\n"
                 + line("15.000", "0xdcb8", "look_assist.apply.result", result()) + "\n")
        failure = compare.play_after_landing_failure(compare.parse_log(arm() + later), "arm")
        self.assertIn("comes before the analysis landed", failure or "")
        landed = (line("12.000", "0xdcb8", "play.toggled.begin", "checked=0 position=0") + "\n"
                  + line("13.000", "0xdcb8", "look_assist.setSliders.frame_ready_apply", "analysis_frame=0") + "\n"
                  + line("14.000", "0xdcb8", "look_assist.apply.result", result()) + "\n"
                  + line("15.000", "0xdcb8", "play.toggled.begin", "checked=1 position=0") + "\n")
        self.assertIsNone(compare.play_after_landing_failure(compare.parse_log(arm() + landed), "arm"))

    def test_adversary_a2_a_toggle_end_before_its_result_does_not_land(self):
        rows = [l for l in arm().splitlines() if "look_assist.apply.result" not in l and "play.toggled.begin" not in l]
        rows.append(line("12.000", "0xdcb8", "play.toggled.begin", "checked=1 position=0"))
        rows.append(line("13.000", "0xdcb8", "look_assist.apply.result", result()))
        failure = compare.play_after_landing_failure(compare.parse_log("\n".join(rows) + "\n"), "arm")
        self.assertIn("comes before the analysis landed", failure or "")

    def test_adversary_a3_the_clip_load_route_has_no_toggle_end(self):
        log = arm().replace("look_assist.toggle.frame_ready_apply", "look_assist.setSliders.frame_ready_apply")
        log = log.replace("look_assist.toggle.end", "look_assist.setSliders.end")
        self.assertEqual(compare.run(log, log)["verdict"], "identical")
        self.assertEqual(compare.measures(compare.parse_log(log))["result_gap_ms"], 6000.0)

    def test_adversary_a4_empty_values_and_an_earlier_empty_result_fail_closed(self):
        empty_state = (
            "look_assist_enabled=1 look_assist_diagnostics_valid=1 look_assist_scene= exposure= contrast= pivot= shadows= "
            "highlights= vibrance= temperature= tint= raw_black= raw_white= chroma_smooth= look_assist_flavor="
        )
        log = arm(visual_line=empty_state)
        report = compare.run(log, log)
        self.assertEqual(report["verdict"], "differs")
        self.assertTrue(any("has no temperature" in f for f in report["failures"]), report)
        early = line("00.000", "0x1", "look_assist.apply.result", "") + "\n" + arm()
        self.assertEqual(compare.run(early, early)["verdict"], "differs")

    def test_adversary_a5_an_unreadable_measure_does_not_stop_the_report(self):
        log = arm().replace("wait_ms=3333", "wait_ms=1.5")
        report = compare.run(log, log)
        self.assertEqual(report["verdict"], "identical")
        self.assertIsNone(report["control"]["wait_ms"])
        bad_stamp = arm().replace("2026-11-05T10:39:08", "not-a-stamp")
        self.assertIsNone(compare.measures(compare.parse_log(bad_stamp)).get("toggle_gap_ms"))

    def test_measures_read_wait_and_the_control_block(self):
        got = compare.measures(compare.parse_log(arm()))
        self.assertEqual(got["wait_ms"], 3333)
        self.assertEqual(got["toggle_gap_ms"], 7000.0)
        self.assertNotIn("timing", got)
        timed = arm() + line("30.000", "0x1", "look_assist.apply.timing", "total_ms=12.0 gui_block_max_ms=4.0 route=worker") + "\n"
        self.assertEqual(compare.measures(compare.parse_log(timed))["timing"]["gui_block_max_ms"], "4.0")


def digest(keys):
    return hashlib.sha256((keys or "").encode("ascii")).hexdigest()


def sampler_line(keys):
    """The sampler's own record, which the player writes just before the completion."""
    return line("10.949", "0x1", "look_assist.dynamic.sampler",
                "mode=child fallback=none elapsed_ms=1840 curve_sha256=" + digest(keys))


def completion(keys, /, **changed):
    """Both lines of one landed measurement. A field given as None is left out."""
    count = len(keys.split(";"))
    values = {"keyframes": count, "dynamic": int(count > 1), "curve_source": "measured", "measured_keyframes": count,
              "measured_dynamic": int(count > 1), "trim_exp": 0, "trim_temp": 0, "trim_tint": 0, "keys": keys,
              "measured_keys": keys, "curve_sha256": digest(changed.get("keys", keys)), "measured": 1,
              "binding_sha256": "c" * 64, "open_generation": 3, "inputs_sha256": "a" * 64,
              "raw_black": 20470, "raw_white": 16200, "chroma_smooth": 0, **changed}
    text = " ".join(f"{key}={value}" for key, value in values.items() if value is not None)
    return (sampler_line(values["measured_keys"]) + "\n"
            + line("10.950", "0x1", "look_assist.dynamic.sample_complete", text))


class DynamicCompletionTests(unittest.TestCase):
    start = line("09.100", "0x1", "look_assist.dynamic.sample_start",
                 "cut_in=0 cut_out=90 anchor=30 exp=0 temp=6000 tint=0 raw_fixes_enabled=1 inputs_sha256=" + "a" * 64)
    four_keys = "0:0:6000:0;30:10:5900:0;60:20:5800:1;90:30:5700:2"
    done = completion(four_keys)
    single = completion("30:0:6000:0")   # a clip whose samples collapsed to the anchor
    refresh = line("10.951", "0x1", "frame_refresh.request",
                   "reason=look-assist-dynamic-ready reset_current=1 file_loaded=1 play_checked=0 position=0")
    toggle = line("11.000", "0x1", "play.toggled.begin", "checked=1 file_loaded=1 position=0 cut_in=1 cut_out=91")
    toggled = line("11.000", "0x1", "play.toggled.end", "checked=1 position=0")
    trigger = line("11.001", "0x1", "play.triggered.begin",
                   "checked=1 action_checked=1 file_loaded=1 position=0 cut_in=1 cut_out=91")
    triggered = line("11.001", "0x1", "play.triggered.end", "checked=1 reason=no_audio action_checked=1 position=0"
                     + " play_raw=1 play_iso=1 play_interp=0 play_alias=0 play_fullres=1"
                     + " play_force_mean=1 play_disable_alias=0 play_scale=1"
                     + " play_raw_black=20470 play_raw_white=16200 play_chroma=0"
                     + " binding_sha256=" + "c" * 64 + " open_generation=3")
    play = "\n".join((toggle, toggled, trigger, triggered))

    def test_rejected_pass_cannot_supply_a_completion_or_duration(self):
        rejection = line("10.949", "0x1", "look_assist.dynamic.sample_rejected", "reason=grade_changed")
        trace = self.trace(self.start, rejection, self.done, self.refresh, self.play)
        report = compare.run(trace, trace, require_dynamic=True)
        self.assertTrue(report["failures"])
        self.assertIsNone(report["control"].get("dynamic_ms"))

    def test_identical_arms_cannot_excuse_contradictory_raw_settings(self):
        trace = self.trace(self.start, self.done, self.refresh, self.play)
        for before, after in (("play_raw=1", "play_raw=0"), ("raw_white=16200", "raw_white=2047"),
                              ("raw_black=20470", "raw_black=162000")):
            broken = trace.replace(before, after)
            self.assertNotEqual(trace, broken)
            self.assertTrue(compare.run(broken, broken, require_dynamic=True)["failures"])

    def _grade_bindings(self):
        with open(os.path.join(_ROOT, "platform", "qt", "MainWindow.cpp"), encoding="utf-8") as stream:
            source = stream.read()
        grade, rest = source.split("QByteArray MainWindow::dynamicSamplingGrade(", 1)[1].split(
            "QString MainWindow::dynamicReplayBinding(", 1)
        replay, delivery = rest.split("void MainWindow::startDynamicLookAssistSamplingForReceipt(", 1)
        return grade, replay, delivery.split("ACTIVE_RECEIPT->setLookAssistKeyframes(", 1)[0]

    def test_playback_scale_is_only_part_of_replay_identity(self):
        grade, replay, _ = self._grade_bindings()
        for setting in ("effectivePlaybackScaleFactorForRequest()", "m_playbackQualityMode"):
            self.assertNotIn(setting, grade)
            self.assertIn(setting, replay)

    def test_manual_recuts_keep_in_clip_keys_without_weakening_replay(self):
        grade, replay, delivery = self._grade_bindings()
        for control in ("CutIn", "CutOut"):
            reset = "live.set" + control + "( 0 );"
            self.assertIn(reset, grade)
            self.assertLess(grade.index("captureReceiptControls"), grade.index(reset))
            self.assertLess(grade.index(reset), grade.index("writeXmlElementsToFile"))
            self.assertNotIn(reset, replay)
        self.assertIn("curveFitsSource( result.curve, totalFrames )", delivery)

    def test_each_play_matches_its_selected_dual_iso_settings(self):
        good = self.trace(self.start, self.done, self.refresh, self.play)
        for selected in range(3):
            for runtime in range(3):
                if runtime == selected:
                    continue
                bad = good.replace("dual_iso_mode=1", f"dual_iso_mode={selected}").replace(
                    "play_iso=1", f"play_iso={runtime}")
                with self.subTest(selected=selected, runtime=runtime):
                    self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])
        for token in ("play_interp", "play_alias", "play_fullres"):
            bad = good.replace(token + "=1", token + "=0") if token == "play_fullres" else good.replace(token + "=0", token + "=1")
            self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])
        # A later valid Play cannot repair a contradictory first one.
        bad = good.replace("play_iso=1", "play_iso=0") + "\n" + self.play
        self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])
        preview = good.replace("dual_iso_mode=1", "dual_iso_mode=2").replace(
            "play_iso=1 play_interp=0", "play_iso=2 play_interp=1").replace(
            "play_fullres=1 play_force_mean=1", "play_fullres=0 play_force_mean=0")
        self.assertFalse(compare.run(preview, preview, require_dynamic=True)["failures"])
        rescued = good.replace("dual_iso_alias_map=0", "dual_iso_alias_map=1")
        self.assertFalse(compare.run(rescued, rescued, require_dynamic=True)["failures"])

    @staticmethod
    def _selection(mode, interp, alias, fullres):
        return (f"dual_iso_mode={mode} dual_iso_interp={interp} dual_iso_alias_map={alias} dual_iso_fullres={fullres}")

    def _shown(self, *chosen):
        """The selection on screen after the sample, as the smoke run logs it."""
        text = visual().replace(self._selection(1, 0, 0, 1), self._selection(*chosen))
        self.assertIn(self._selection(*chosen), text)
        return line("10.960", "0x1", "gui_smoke.visual_state", text)

    def _play_of(self, mode, interp, alias, fullres):
        """A Play whose runtime agrees with this selection and that repeats the binding of the sample."""
        interp, alias, fullres = (1, 0, 0) if mode == 2 else (interp, alias, fullres)
        before = "play_iso=1 play_interp=0 play_alias=0 play_fullres=1 play_force_mean=1"
        self.assertIn(before, self.play)
        return self.play.replace(before, f"play_iso={mode} play_interp={interp} play_alias={alias} play_fullres={fullres}"
                                         f" play_force_mean={int(mode == 1)}")

    def test_a_dual_iso_selection_changed_after_the_sample_is_refused_with_its_reason(self):
        # Both literal inputs of the review of 259b9370: an HQ sample, then Fast or Off, and Play repeats the binding of the sample.
        fast = self.play.replace("play_iso=1 play_interp=0 play_alias=0 play_fullres=1 play_force_mean=1",
                                 "play_iso=2 play_interp=1 play_alias=0 play_fullres=0 play_force_mean=0")
        off = self.play.replace("play_iso=1", "play_iso=0").replace("play_force_mean=1", "play_force_mean=0")
        for mode, play in ((2, fast), (0, off)):
            with self.subTest(mode=mode):
                self.assertNotEqual(self.play, play)
                trace = self.trace(self.start, self.done, self.refresh, self._shown(mode, 0, 0, 1), play)
                report = compare.run(trace, trace, require_dynamic=True)
                self.assertNotEqual("identical", report["verdict"])
                self.assertTrue(any("the Dual ISO selection changed at line" in text for text in report["failures"]), report["failures"])
        # The healthy HQ row, with and without the same selection shown once more.
        for shown in ((), (self._shown(1, 0, 0, 1),)):
            trace = self.trace(self.start, self.done, self.refresh, *shown, self.play)
            report = compare.run(trace, trace, require_dynamic=True)
            self.assertEqual("identical", report["verdict"])
            self.assertEqual([], report["failures"])

    def test_play_after_any_other_dual_iso_selection_needs_a_new_sample(self):
        # Every pair of a sampled and a later selection. The answer is known: only the sampled selection may play.
        choices = list(itertools.product(range(3), (0, 1), (0, 1), (0, 1)))
        parts = self.toggle, self.toggled, self.trigger, self.triggered
        stop = [event.replace("checked=1", "checked=0") for event in parts]

        def refused(sampled, *events):
            log = self.trace(self.start, self.done, self.refresh, *events).replace(
                self._selection(1, 0, 0, 1), self._selection(*sampled), 1)
            return compare.dynamic_replay(compare.parse_log(log), "arm")[1]

        accepted = 0
        for sampled, later in itertools.product(choices, choices):
            with self.subTest(sampled=sampled, later=later):
                shown, play = self._shown(*later), self._play_of(*later)
                failure = refused(sampled, shown, play)
                self.assertEqual(sampled == later, failure is None, failure)
                accepted += failure is None
                # A new sample and its binding after the change are the evidence that was missing.
                self.assertIsNone(refused(sampled, shown, self.start, self.done, self.refresh, play))
                if sampled != later:
                    self.assertIn("the Dual ISO selection changed at line", failure)
                    # A change that is undone, and one made between two Plays.
                    self.assertIsNotNone(refused(sampled, shown, self._shown(*sampled), self._play_of(*sampled)))
                    self.assertIsNotNone(refused(sampled, self._play_of(*sampled), *stop, shown, play))
        self.assertEqual(len(choices), accepted)

    # An analysis forgets the selection shown before it. A smoke run writes its selection after the look has settled, so after the sample.
    analysis = line("09.000", "0x1", "look_assist.setSliders.frame_ready_apply", "analysis_frame=0")
    analysed = line("09.050", "0x1", "look_assist.apply.result", result())

    def test_a_sample_with_no_selection_shown_before_it_is_not_bound_by_the_next_one(self):
        hq, fast = (1, 0, 0, 1), (2, 0, 0, 1)
        sampled = self.analysis, self.start, self.done, self.refresh

        def refused(*events):
            return compare.dynamic_replay(compare.parse_log(self.trace(*sampled, *events)), "arm")[1]

        for chosen in (hq, fast):
            self.assertIn("no Dual ISO selection is known for the sample", refused(self._shown(*chosen), self._play_of(*chosen)) or "")
        self.assertIn("no Dual ISO selection is known for the sample",
                      refused(self._shown(*hq), self._shown(*fast), self._play_of(*fast)) or "")

    def _recorded(self, *chosen):
        """The request of a sample that records its own Dual ISO selection."""
        return self.start + " " + self._selection(*chosen)

    def test_a_selection_first_shown_after_the_sample_never_gives_identical(self):
        # Both literal inputs of the review of 2316e99f, Fast and Off, and HQ: Play agrees with the late row and repeats the binding.
        for chosen in ((2, 0, 0, 1), (0, 0, 0, 1), (1, 0, 0, 1)):
            with self.subTest(chosen=chosen):
                log = self.trace(self.analysis, self.analysed, self.start, self.done, self.refresh, self._shown(*chosen), self._play_of(*chosen))
                report = compare.run(log, log, require_dynamic=True)
                self.assertNotEqual("identical", report["verdict"])
                self.assertTrue(any("no Dual ISO selection is known for the sample" in text for text in report["failures"]), report["failures"])

    def test_the_selection_recorded_with_the_sample_decides_for_every_pair(self):
        # Every pair of a recorded and a shown selection, in the order of a real smoke run. Only the recorded one may play.
        choices = list(itertools.product(range(3), (0, 1), (0, 1), (0, 1)))
        accepted = 0
        for sampled, shown in itertools.product(choices, choices):
            chain = self._recorded(*sampled), self.done, self.refresh
            late = self.trace(self.analysis, self.analysed, *chain, self._shown(*shown), self._play_of(*shown))
            # The same with the row before the sample only: a change that no row shows, but that the request records.
            early = self.trace(self.analysis, self.analysed, self._shown(*shown), *chain, self._play_of(*shown))
            with self.subTest(sampled=sampled, shown=shown):
                for log in (late, early):
                    failure = compare.dynamic_replay(compare.parse_log(log), "arm")[1]
                    self.assertEqual(sampled == shown, failure is None, failure)
                    accepted += failure is None
        self.assertEqual(2 * len(choices), accepted)
        healthy = self.trace(self.analysis, self.analysed, self._recorded(1, 0, 0, 1), self.done, self.refresh, self._shown(1, 0, 0, 1), self.play)
        report = compare.run(healthy, healthy, require_dynamic=True)
        self.assertEqual(("identical", []), (report["verdict"], report["failures"]))

    def test_a_partial_or_invalid_recorded_selection_is_refused(self):
        tokens = self._selection(1, 0, 0, 1).split()
        for at, token in enumerate(tokens):
            name = token.split("=")[0]
            for text in ("", name + "=", name + "=3", name + "=-1", name + "=01", name + "=x", token + " " + token):
                with self.subTest(field=name, text=text):
                    request = self.start + " " + " ".join(tokens[:at] + [text] * bool(text) + tokens[at + 1:])
                    self.assertTrue(self._failures(request, self.done, self.refresh, self._shown(1, 0, 0, 1), self.play))
                    if not text.endswith("=01"):    # the same number in another text, refused by the comparison with the row shown
                        self.assertEqual([name], self._named(request))

    def _named(self, request):
        """What strict replay names in its refusal of this sample record, behind an earlier healthy HQ row. None when it is accepted."""
        log = self.trace(request, self.done, self.refresh, self._shown(1, 0, 0, 1), self.play)
        report = compare.run(log, log, require_dynamic=True)
        self.assertEqual("differs" if report["failures"] else "identical", report["verdict"])
        if not report["failures"]:
            return None
        at_fault, = {text.split(": ", 1)[1] for text in report["failures"]}     # both arms give the same reason
        self.assertIn("look_assist.dynamic.sample_start", at_fault)
        return at_fault.rsplit(": ", 1)[1].split(", ")

    @staticmethod
    def _spellings(name):
        """Every way of another case or other marks that these tests know for one field name. The exact name is not among them."""
        words = name.split("_")
        camel = words[0] + "".join(word.capitalize() for word in words[1:])
        return (name.upper(), name.capitalize(), name.title(), name[:-1] + name[-1].upper(), "_".join([words[0].upper()] + words[1:]),
                camel, camel[0].upper() + camel[1:], name.replace("_", ""), name.replace("_", "-"), name.replace("_", "."),
                name + "_", "_" + name, "x." + name, "!" + name)

    def test_a_recorded_selection_in_another_spelling_is_refused_by_its_name(self):
        # The literal inputs of the review of 492d3525 are the first spelling: one field alone on the sample, behind an earlier healthy HQ
        # row. With the value of that row or with another one, it is a record that is wrong and never an older log without a record.
        values = dict(token.split("=") for token in self._selection(1, 0, 0, 1).split())
        others = dict(token.split("=") for token in self._selection(2, 1, 1, 0).split())
        self.assertIsNone(self._named(self.start))
        points = 0
        for name in values:
            for spelling in self._spellings(name):
                for value in (values[name], others[name]):
                    alone = self.start + f" {spelling}={value}"
                    # The same field in a record whose three others are exact, and beside its exact name.
                    rest = " ".join(f"{key}={spelt}" for key, spelt in values.items() if key != name)
                    for request in (alone, f"{alone} {rest}", f"{alone} {rest} {name}={values[name]}"):
                        with self.subTest(request=request[len(self.start):]):
                            self.assertNotEqual(name, spelling)
                            # A name with marks that no field has is quoted whole. One that is there twice but for its case is named twice.
                            named = [spelling if spelling.isidentifier() else f"'{spelling}={value}'"]
                            if spelling.casefold() == name and f" {name}=" in request:
                                named.append(name)
                            self.assertEqual(named, self._named(request))
                            points += 1
        self.assertEqual(4 * 14 * 2 * 3, points)

    def test_the_sample_record_is_read_by_a_closed_list_of_names(self):
        # The four literal inputs of the review of 42c65cba, each alone on the sample behind an earlier healthy HQ row. Then text that is
        # no field at all, and a name that has nothing to do with Dual ISO.
        recorded = self._recorded(1, 0, 0, 1)
        for text, named in (("dual_iso_mdoe=2", ["dual_iso_mdoe"]), ("dual_iso_inter=1", ["dual_iso_inter"]),
                            ("dual_iso_alis_map=1", ["dual_iso_alis_map"]), ("dual_iso_fulres=0", ["dual_iso_fulres"]),
                            ("lens=50", ["lens"]), ("lens=", ["lens"]), ("2", ["'2'"]), ("dual_iso_mode 2", ["'dual_iso_mode'", "'2'"]),
                            ("dual_iso_mode =2", ["'dual_iso_mode'", "'=2'"]), ("=dual_iso_mode=2", ["'=dual_iso_mode=2'"]),
                            ("dual_iso=mode=2", ["dual_iso"]), ("dual_iso_mode:2", ["'dual_iso_mode:2'"]), ("exp", ["'exp'"]),
                            ("dual_\u0131so_mode=2", ["'dual_\\u0131so_mode=2'"]), ("dual_iso_mode\u200b=2", ["'dual_iso_mode\\u200b=2'"])):
            for request in (f"{self.start} {text}", f"{recorded} {text}", self.start.replace("cut_in=0", f"{text} cut_in=0")):
                with self.subTest(request=ascii(request.split("sample_start ")[1])):
                    self.assertEqual(named, self._named(request))
        names = [token.split("=")[0] for token in self._selection(1, 0, 0, 1).split()]
        self.assertEqual([name.upper() for name in names], self._named(self.start + " " + self._selection(1, 0, 0, 1).upper()))
        # The four stand there together or not at all.
        for count in range(5):
            for kept in itertools.combinations(self._selection(1, 0, 0, 1).split(), count):
                with self.subTest(kept=kept):
                    missing = [name for name in names if name not in [token.split("=")[0] for token in kept]]
                    self.assertEqual(None if count in (0, 4) else missing, self._named(" ".join((self.start,) + kept)))
        # An older log, which has none of them, is judged by the selection shown before it, and refused when there is none.
        self.assertIsNone(compare.dynamic_replay(compare.parse_log(self.trace(self.start, self.done, self.refresh, self.play)), "arm")[1])
        unknown = self.trace(self.analysis, self.analysed, self.start, self.done, self.refresh, self._shown(1, 0, 0, 1), self.play)
        self.assertIn("no Dual ISO selection is known", compare.dynamic_replay(compare.parse_log(unknown), "arm")[1] or "")

    def test_a_name_with_one_letter_changed_is_refused_every_time(self):
        # The oracle is the change itself. The first form is a whole record. The second is an older log with this one field after it.
        rng = random.Random(1089)
        whole = self._recorded(1, 0, 0, 1)
        fields = [token.split("=", 1) for token in whole.split("sample_start ")[1].split()]
        self.assertEqual(12, len(fields))
        self.assertIsNone(self._named(whole))
        changes = {"swap": lambda text, at: text[:at] + text[at + 1:at + 2] + text[at] + text[at + 2:],
                   "drop": lambda text, at: text[:at] + text[at + 1:], "double": lambda text, at: text[:at + 1] + text[at:],
                   "case": lambda text, at: text[:at] + text[at].swapcase() + text[at + 1:]}
        seen = dict.fromkeys(itertools.product([name for name, _value in fields], changes), 0)
        for number in range(1500):
            name, value = rng.choice(fields)
            kind = rng.choice(list(changes))
            changed = changes[kind](name, rng.randrange(len(name)))
            if changed == name:         # a mark has no case, and the last or an equal letter has no swap
                continue
            seen[name, kind] += 1
            with self.subTest(number=number, name=name, changed=changed):
                self.assertEqual([changed], self._named(whole.replace(f" {name}=", f" {changed}=", 1)))
                other = [changed, name] if changed.casefold() == name and f" {name}=" in self.start else [changed]
                self.assertEqual(sorted(other), sorted(self._named(f"{self.start} {changed}={value}")))
        self.assertGreater(min(seen.values()), 3)

    @staticmethod
    def _placed(log, folder, number=1758):
        """The log of a debug build: the sink ends every trace line with the source place of the one writer."""
        return "\n".join(f"{text} ({folder}MainWindow.cpp:{number})" if "interaction_trace" in text else text for text in log.split("\n"))

    def _strict(self, control, treatment):
        report = compare.run(control, treatment, require_dynamic=True)
        return report["verdict"], report["failures"], report["differences"]

    def _healthy(self, *stop):
        return self.trace(self._recorded(1, 0, 0, 1), self.done, self.refresh, self._shown(1, 0, 0, 1), self.play, *stop)

    # A parenthesis, "=", both, a space, and folder names that read like fields of a record. Then one build with its sources in one folder,
    # and three folders with a mark that some readers take for the end of a line.
    folders = ("C:/fake/", "C:/Build (Debug)/platform/qt/", "C:/Build=Debug/platform/qt/", "C:/Build(Debug)=x/platform/qt/", "C:/my builds/platform/qt/",
               "C:/a (b) exp=5 (dual_iso_mode=2)/qt/", "/tmp/x final_temp=1 (c/qt/", "..\\(x86) =\\qt\\", " (", "",
               "C:/Build\u2028One/qt/", "C:/Build\x85One/qt/", "C:/Build\u2029One/qt/")
    look_alike = " (dual_iso_mdoe 2/MainWindow.cpp:1758)"

    def test_a_log_with_source_places_is_refused_in_each_arm_and_in_both(self):
        # Every trace row is read as it stands. The place of a debug build is text like any other, whatever its path is.
        for request, folder, end in itertools.product((self.start, self._recorded(1, 0, 0, 1)), self.folders, ("\n", "\r\n")):
            log = self.trace(request, self.done, self.refresh, self._shown(1, 0, 0, 1), self.play)
            good, placed = log.replace("\n", end), self._placed(log, folder).replace("\n", end)
            self.assertEqual(log.count("interaction_trace"), placed.count("MainWindow.cpp:1758)"))
            self.assertEqual(("identical", [], []), self._strict(good, good))
            for arms, roles in (((placed, good), {"control"}), ((good, placed), {"treatment"}), ((placed, placed), {"control", "treatment"})):
                with self.subTest(recorded=request != self.start, folder=folder, end=end, roles=sorted(roles)):
                    verdict, failures, _differences = self._strict(*arms)
                    self.assertEqual("differs", verdict)
                    self.assertEqual(roles, {text.split(":")[0] for text in failures if " at line " in text}, failures)

    def test_damage_that_repeats_on_every_trace_line_is_refused_by_name(self):
        # The literal inputs of the reviews of 0f38c93e, c08e06d4 and 9693ae40.
        repeated = " (dual_iso_mdoe=2 2/MainWindow.cpp:1760)"
        for request in (self.start, self._recorded(1, 0, 0, 1)):
            good = self.trace(request, self.done, self.refresh, self._shown(1, 0, 0, 1), self.play)
            for damage, named in ((repeated, "dual_iso_mdoe, '(dual_iso_mdoe=2'"), (self.look_alike, "'(dual_iso_mdoe', '2/MainWindow.cpp:1758)'"),
                                  (" (C:/fake/MainWindow.cpp:1758)", "'(C:/fake/MainWindow.cpp:1758)'"), (" (lost)", "'(lost)'")):
                bad = "\n".join(text + damage if "interaction_trace" in text else text for text in good.split("\n"))
                for arms, roles in (((bad, good), ["control"]), ((good, bad), ["treatment"]), ((bad, bad), ["control", "treatment"])):
                    with self.subTest(recorded=request != self.start, damage=damage, roles=roles):
                        verdict, failures, differences = self._strict(*arms)
                        self.assertEqual(("differs", len(roles)), (verdict, len(failures)), failures)
                        for role, failure in zip(roles, failures):
                            self.assertTrue(failure.startswith(role + ": look_assist.dynamic.sample_start at line "), failures)
                            self.assertTrue(all(name in failure for name in named.split(", ")), failures)
                        self.assertEqual(len(roles) == 1, bool(differences))

    def test_text_that_looks_like_a_source_place_is_refused_by_name(self):
        named = ["'(dual_iso_mdoe'", "'2/MainWindow.cpp:1758)'"]
        for request in (self.start, self._recorded(1, 0, 0, 1)):
            self.assertEqual(named, self._named(request + self.look_alike))
        for text in ("(Other.cpp:5)", "(MainWindow.cpp)", "(MainWindow.cpp:0)", "(xMainWindow.cpp:5)", "(MainWindow.cpp:5)", "(MainWindow.cpp:5) 2",
                     "(../../platform/qt/MainWindow.cpp:28545)", "(..\\..\\platform\\qt\\MainWindow.cpp:28545)", "(C:/a b/qt/MainWindow.cpp:28545)",
                     "(dual_iso_mode=2/MainWindow.cpp:5)", "(a) dual_iso_mode 2/MainWindow.cpp:5)"):
            with self.subTest(text=text):
                self.assertTrue(self._named(f"{self.start} {text}"))

    def test_text_behind_any_one_row_is_a_difference(self):
        # The oracle is the change itself. Text behind a row that the tool reads by some of its fields, or by its event alone, was read past.
        stop = [event.replace("checked=1", "checked=0") for event in (self.toggle, self.toggled, self.trigger, self.triggered)]
        extra = (line("00.100", "0x1", "look_assist.toggle.begin", "checked=1 baseline_valid=1"),
                 line("00.200", "0x1", "look_assist.setSliders.begin", "enabled=0 file_loaded=1"),
                 line("00.300", "0x1", "look_assist.setSliders.end", "enabled=0 baseline_valid=1"),
                 line("00.400", "0x1", "look_assist.dynamic.toggle", "checked=1 look_assist_enabled=1 frame=0"),
                 line("00.500", "0x1", "look_assist.dynamic.sample_rejected", "reason=grade_changed"),
                 line("00.600", "0x1", "look_assist.apply.timing", "total_ms=12.0 gui_block_max_ms=4.0 route=worker"))
        lines = "\n".join((*extra, self._healthy(*stop))).split("\n")
        self.assertEqual({*compare._DYNAMIC_EVENTS, *compare._NAMED_EVENTS, *compare.COMPARED_EVENTS, compare.VISUAL_STATE_EVENT},
                         {row.split("event=")[1].split()[0] for row in lines} | {"look_assist.setSliders.frame_ready_apply"})
        rng = random.Random(60)
        marks = "()=.:/\\'\"%\t\xa0\u3000\u2603\u2028abcXYZ019_-"

        def made(length):
            return " " + "".join(rng.choice(marks) for _ in range(rng.randrange(1, length)))

        for end in ("\n", "\r\n"):
            healthy = end.join(lines)
            self.assertEqual(("identical", [], []), self._strict(healthy, healthy))
            for at, row in enumerate(lines):
                event, *fields = row.split("event=")[1].split()
                names = [field.split("=")[0] for field in fields]
                for text in [" (C:/fake/MainWindow.cpp:1758)", " x", " x=1", " =", " \u3000", f" {rng.choice(names)}=7", f" {names[0].upper()}=1",
                             *(made(12) for _ in range(12))]:
                    bad = end.join(lines[:at] + [row + text] + lines[at + 1:])
                    with self.subTest(event=event, text=text, end=end):
                        self.assertEqual("differs", self._strict(healthy, bad)[0])
                        self.assertEqual("differs", self._strict(bad, healthy)[0])
            for number in range(60):
                text = made(24)
                bad = end.join(row + text for row in lines)
                with self.subTest(number=number, text=text, end=end):
                    for arms in ((healthy, bad), (bad, healthy), (bad, bad)):
                        self.assertEqual("differs", self._strict(*arms)[0])

    def test_the_difference_names_the_arm_the_event_and_the_line(self):
        good = self._healthy()
        lines = good.split("\n")
        at = next(at for at, row in enumerate(lines) if "event=play.toggled.begin " in row)
        for text, name in ((" x=1", "x"), (" (C:/a\u2603b.cpp:7)", "'(C:/a\\u2603b.cpp:7)'")):
            bad = "\n".join(lines[:at] + [lines[at] + text] + lines[at + 1:])
            self.assertEqual(("differs", [], [f"play.toggled.begin: {name} at line {at + 1} is in the treatment only"]), self._strict(good, bad))
            self.assertEqual(("differs", [], [f"play.toggled.begin: {name} at line {at + 1} is in the control only"]), self._strict(bad, good))

    def test_healthy_arms_may_have_other_rows_and_gpu_texts(self):
        # As in two release logs of one player: the GPU texts have spaces when that route is taken, and the count of refresh requests differs.
        good = self._healthy()
        recorded = self._recorded(1, 0, 0, 1)
        other = line("08.900", "0x1", "frame_refresh.request", "reason=other reset_current=1 file_loaded=1 play_checked=0 position=0")
        stop = [event.replace("checked=1", "checked=0") for event in (self.toggle, self.toggled, self.trigger, self.triggered)]
        for treatment in (good.replace("gpu16_preview_active=1", "renderer=NVIDIA GeForce RTX 3060 / AMaZE error=0 gpu16_preview_active=1"),
                          good.replace(recorded, other + "\n" + recorded), self._healthy(*stop), good.replace("\n", "\r\n"),
                          line("00.100", "0x1", "look_assist.apply.timing", "total_ms=12.0 route=worker") + "\n" + good,
                          good.replace("wait_ms=3333", "wait_ms=1"), good.replace("elapsed_ms=1840", "elapsed_ms=9")):
            self.assertNotEqual(good, treatment)
            self.assertEqual(("identical", [], []), self._strict(good, treatment))
            self.assertEqual(("identical", [], []), self._strict(treatment, good))

    def test_every_event_that_a_healthy_replay_needs_is_needed(self):
        good = self._healthy()
        for event in ("look_assist.apply.result", "look_assist.dynamic.sample_start", "look_assist.dynamic.sampler",
                      "look_assist.dynamic.sample_complete", "frame_refresh.request", "play.toggled.begin", "play.triggered.end"):
            with self.subTest(event=event):
                without = "\n".join(text for text in good.split("\n") if f"event={event} " not in text)
                self.assertNotEqual(good, without)
                self.assertEqual("differs", self._strict(without, without)[0])

    def test_a_separator_character_is_refused_wherever_it_stands(self):
        good = self._healthy()
        # The literal input of the review of 9693ae40: a debug log with a bare CR in front of the source place of one row.
        placed = self._placed(good, "C:/A/")
        request = self._recorded(1, 0, 0, 1)
        bad = placed.replace(request + " (", request + "\r (")
        self.assertNotEqual(placed, bad)
        for other in (good, placed):
            for arms, role in (((bad, other), "control"), ((other, bad), "treatment")):
                verdict, failures, _differences = self._strict(*arms)
                self.assertEqual("differs", verdict)
                self.assertIn(role + ": unsupported log record separator", failures)
        for mark in "\u2028\u2029\x85\v\f\x1c\x1d\x1e":
            another = f"[2026-11-05T10:39:00.000Z] [INFO] [0x1] other (C:/Build{mark}One/qt/Other.cpp:7)\n"
            # In a source place, in a record, on a line of another writer, between two records, and at a bare CR.
            for bad in (self._placed(good, f"C:/Build{mark}One/qt/"), good.replace("scene=night ", f"scene=night{mark} "), another + good, good + mark,
                        good.replace("\n", "\r", 1)):
                with self.subTest(mark=ascii(mark)):
                    self.assertNotEqual(good, bad)
                    for strict in (True, False):
                        report = compare.run(bad, good, require_dynamic=strict)
                        self.assertEqual("differs", report["verdict"])
                        self.assertIn("control: unsupported log record separator", report["failures"])

    @staticmethod
    def _files(folder, *logs):
        paths = [os.path.join(folder, name) for name in ("control.log", "treatment.log")]
        for path, text in zip(paths, logs):
            with open(path, "w", encoding="utf-8", newline="") as stream:
                stream.write(text)
        return paths

    def test_the_command_line_has_no_option_that_takes_text_off(self):
        good = self._healthy()
        placed = self._placed(good, "C:/fake/")
        with tempfile.TemporaryDirectory() as folder:
            for logs, code in (((good, good), 0), ((good, placed), 1), ((placed, good), 1), ((placed, placed), 1)):
                paths = self._files(folder, *logs)
                with contextlib.redirect_stdout(io.StringIO()) as out:
                    self.assertEqual(code, compare.main([*paths, "--require-dynamic"]))
                self.assertEqual("identical" if code == 0 else "differs", out.getvalue().split("\n")[0])
                for option in ("--control-place", "--treatment-place"):
                    for given in ([option, "C:/fake/MainWindow.cpp:1758"], [option + "=C:/fake/MainWindow.cpp:1758"]):
                        with self.subTest(given=given), contextlib.redirect_stderr(io.StringIO()) as problem:
                            with self.assertRaises(SystemExit) as ended:
                                compare.main([*paths, "--require-dynamic", *given])
                            self.assertEqual(2, ended.exception.code)
                            self.assertIn("unrecognized arguments: " + option, problem.getvalue())

    def test_a_refusal_is_printed_whatever_the_encoding_of_the_output_is(self):
        # The first case is the literal input of the review of 9693ae40. The others put text of a log into the other kinds of message.
        good = self._healthy()
        damaged = "[2026-11-05T10:39:00.000Z] [INFO] [0x1] interaction_trace event=look_assist.bad\u2603 x=1\n" + good
        cases = ((damaged, "control: invalid event name look_assist.bad\\u2603 at line 1"),
                 (good.replace("scene=night median", "scene=n\xefght\U0001f319 median"), "scene: control=n\\xefght\\U0001f319 treatment=night"),
                 (good.replace("look_assist_enabled=1", "look_assist_enabled=\u2603"), "look_assist_enabled=\\u2603"),
                 (good.replace("post_walk_ran=1", "post_walk_ran=\ufffd"), "post_walk_ran=\\ufffd, this arm"))
        options = "--require-dynamic", "--require-walk"
        with tempfile.TemporaryDirectory() as folder:
            for text, named in cases:
                paths = self._files(folder, text, good)
                for encoding in ("cp1252", "ascii", "cp437", "utf-8", "utf-16"):
                    with self.subTest(named=named, encoding=encoding):
                        raw = io.BytesIO()
                        with contextlib.redirect_stdout(io.TextIOWrapper(raw, encoding=encoding, newline="\n")) as out:
                            self.assertEqual(1, compare.main([*paths, *options]))
                        out.flush()
                        printed = raw.getvalue().decode(encoding)
                        self.assertTrue(printed.startswith("differs\n") and printed.isascii(), printed)
                        self.assertIn(named, printed)
                # The JSON report keeps its text.
                with contextlib.redirect_stdout(io.StringIO()) as out:
                    self.assertEqual(1, compare.main([*paths, *options, "--json"]))
                self.assertTrue(out.getvalue().isascii())
                self.assertEqual(compare.run(text, good, require_walk=True, require_dynamic=True), json.loads(out.getvalue()))

    def test_an_event_name_that_the_player_cannot_write_is_refused(self):
        good = self._healthy()
        for name, valid in (("look_assist.other", True), ("other", True), ("frame_refresh.request2", True), ("look_assist.bad\u2603", False),
                            ("play.toggled.begin\u200b", False), ("play.toggled.beg\u0131n", False), ("play-toggled", False), ("(x)", False)):
            for strict in (True, False):
                with self.subTest(name=ascii(name), strict=strict):
                    log = line("00.000", "0x1", name, "x=1") + "\n" + good
                    failures = [] if valid else [f"{role}: invalid event name {name} at line 1" for role in ("control", "treatment")]
                    self.assertEqual(failures, compare.run(log, log, require_dynamic=strict)["failures"])
        with open(os.path.join(_ROOT, "platform", "qt", "MainWindow.cpp"), encoding="utf-8") as stream:
            names = re.findall(r'logInteractionEvent\(\s*QStringLiteral\(\s*"([^"]*)"\s*\)\s*,', stream.read())
        self.assertGreater(len(names), 100)
        self.assertEqual([], [name for name in names if not re.fullmatch("[A-Za-z0-9_.]+", name)])

    def test_the_rows_read_by_name_have_one_list_of_names_each(self):
        # What the comparison of names rests on. A second list for one event, or other text in it, turns this red.
        with open(os.path.join(_ROOT, "platform", "qt", "MainWindow.cpp"), encoding="utf-8") as stream:
            source = stream.read()
        self.assertRegex(source.split('QStringLiteral("gui_smoke.visual_state"),', 1)[1].split(".arg(", 1)[0], r'look_assist_flavor=%48" \)\s*$')
        for event in compare._NAMED_EVENTS:
            lists = set()
            for call in source.split(f'QStringLiteral("{event}"),')[1:]:
                parts = "".join(re.findall(r'"([^"]*)"', call.split(".arg(", 1)[0].split(");", 1)[0])).split()
                self.assertTrue(all(re.fullmatch(r"[A-Za-z0-9_]+=\S+", part) for part in parts), parts)
                lists.add(tuple(part.split("=")[0] for part in parts))
            with self.subTest(event=event):
                # The second list is that of a clip without sound, so both arms of one clip have the same.
                self.assertEqual(2 if event == "play.triggered.end" else 1, len(lists), lists)

    def test_every_trace_line_has_one_writer(self):
        # One writer, with one format around the record, is what the reader knows. A second one turns this red.
        found = {}
        for top in ("src", os.path.join("platform", "qt")):
            for folder, _folders, files in os.walk(os.path.join(_ROOT, top)):
                for name in files:
                    if name.endswith((".c", ".cpp", ".cu", ".h", ".hpp", ".inl", ".m", ".mm")):
                        with open(os.path.join(folder, name), encoding="utf-8", errors="replace") as stream:
                            count = stream.read().count("interaction_trace event")
                        if count:
                            found[name] = found.get(name, 0) + count
        self.assertEqual({"MainWindow.cpp": 1}, found)

    def test_text_that_is_no_field_is_compared_in_strict_replay(self):
        # The other events: a part that the reader takes for no field was left out of the comparison, so two arms that differ there agreed.
        good = self.trace(self._recorded(1, 0, 0, 1), self.done, self.refresh, self.play)
        for event in compare.COMPARED_EVENTS:
            with_text = {text: "\n".join(f"{row} {text}" if f"event={event} " in row else row for row in good.split("\n"))
                         for text in ("post-delta=768", "post-delta=769", "768", "=768")}
            self.assertNotIn(good, with_text.values())
            for (left, control), (right, treatment) in itertools.product({"": good, **with_text}.items(), repeat=2):
                with self.subTest(event=event, left=left, right=right):
                    report = compare.run(control, treatment, require_dynamic=True)
                    self.assertEqual([], report["failures"])
                    self.assertEqual("identical" if left == right else "differs", report["verdict"])
                    self.assertEqual("identical", compare.run(control, treatment)["verdict"])

    def test_a_missing_field_means_an_older_log_for_the_dual_iso_record_only(self):
        # Every other field that the strict reader takes from its events: in another case it is missing, and missing is refused.
        good = self.trace(self._recorded(1, 0, 0, 1), self.done, self.refresh, self._shown(1, 0, 0, 1), self.play)
        self.assertEqual([], compare.run(good, good, require_dynamic=True)["failures"])
        fields = {
            "look_assist.dynamic.sample_start": ("cut_in", "cut_out", "anchor", "exp", "temp", "tint", "raw_fixes_enabled", "inputs_sha256",
                                                 *compare._DUAL_ISO),
            "look_assist.dynamic.sampler": ("mode", "fallback", "elapsed_ms", "curve_sha256"),
            "look_assist.dynamic.sample_complete": (
                "keyframes", "dynamic", "curve_source", "measured_keyframes", "measured_dynamic", "trim_exp", "trim_temp", "trim_tint", "keys",
                "measured_keys", "curve_sha256", "measured", "binding_sha256", "open_generation", "inputs_sha256", "raw_black", "raw_white", "chroma_smooth"),
            "frame_refresh.request": ("reason", "reset_current", "file_loaded", "play_checked", "position"),
            "gui_smoke.visual_state": compare.LOOK_STATE_FIELDS + compare.DYNAMIC_INPUT_FIELDS,
            "play.toggled.begin": ("checked", "file_loaded", "position", "cut_in", "cut_out"),
            "play.toggled.end": ("checked", "position"),
            "play.triggered.begin": ("checked", "action_checked", "file_loaded", "position", "cut_in", "cut_out"),
            "play.triggered.end": ("checked", "action_checked", "position", "binding_sha256", "open_generation",
                                   *compare._PLAY_RUNTIME, *compare._PLAY_CONTROLS)}
        for event, names in fields.items():
            for name in names:
                with self.subTest(event=event, name=name):
                    lines = [text.replace(f" {name}=", f" {name.upper()}=", 1) if f"event={event} " in text else text for text in good.split("\n")]
                    bad = "\n".join(lines)
                    self.assertNotEqual(good, bad)
                    self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])

    def test_the_player_records_the_selection_that_it_samples(self):
        with open(os.path.join(_ROOT, "platform", "qt", "MainWindow.cpp"), encoding="utf-8") as stream:
            source = " ".join(stream.read().split())
        self.assertEqual(1, source.count('"look_assist.dynamic.sample_start"'))
        record = source.split('QStringLiteral("look_assist.dynamic.sample_start"),', 1)[1].split("const int launchExp", 1)[0]
        # The closed list of the reader is what the player writes, in its order and with nothing else between: a new field turns this red.
        self.assertEqual(" ".join(f"{name}=%{at}" for at, name in enumerate(compare._SAMPLE_FIELDS + compare._DUAL_ISO, 1)),
                         "".join(re.findall(r'"([^"]*)"', record)))
        # What the trace writer and the log sink put around it: one space before, and the source place after it.
        self.assertIn('QString message = QStringLiteral("interaction_trace event=%1").arg( event ); '
                      "if( !details.isEmpty() ) message += QLatin1Char(' ') + details; qInfo().noquote() << message;", source)
        for name, text in (("CrashForensics.cpp", "log_line_field::recordLine(timestamp, levelTag(type), thread, sanitized, location);"),
                           ("LogLineField.h", 'QStringLiteral( "[%1] [%2] [%3] %4%5\\n" ).arg( timestamp, level, thread, message, location );'),
                           ("LogLineField.h", 'QStringLiteral( " (%1:%2)" ).arg( QString::fromLocal8Bit( file ), QString::number( line ) );')):
            with open(os.path.join(_ROOT, "platform", "qt", name), encoding="utf-8") as stream:
                self.assertIn(text, stream.read())
        self.assertTrue(record.strip().endswith(
            ".arg( inputsDigest ) .arg( job.receipt.dualIso() ).arg( job.receipt.dualIsoInterpolation() ) "
            ".arg( job.receipt.dualIsoAliasMap() ).arg( job.receipt.dualIsoFrBlending() ) );"), record)
        self.assertEqual(12, record.count(".arg("))
        # The same controls that gui_smoke.visual_state writes, copied to the receipt of the job before the sample.
        controls = source.split("void MainWindow::captureReceiptControls( ReceiptSettings *receipt )", 1)[1][:12000]
        for setter, control in (("DualIso", "DualIso"), ("DualIsoInterpolation", "DualIsoInterpolation"),
                                ("DualIsoAliasMap", "DualIsoAliasMap"), ("DualIsoFrBlending", "DualIsoFullresBlending")):
            self.assertIn(f"receipt->set{setter}( toolButton{control}CurrentIndex() );", controls)

    def test_alias_controls_follow_the_scale_at_each_play(self):
        good = self.trace(self.start, self.done, self.refresh, self.play)
        for scale in (1, 2, 4, 8):
            fixed = good.replace("scale_request=1", f"scale_request={scale}").replace(
                "play_scale=1", f"play_scale={scale}")
            for authored in (0, 1):
                for alias in (0, 1):
                    for disabled in (0, 1):
                        trace = fixed.replace("dual_iso_alias_map=0", f"dual_iso_alias_map={authored}").replace(
                            "play_alias=0", f"play_alias={alias}").replace(
                            "play_disable_alias=0", f"play_disable_alias={disabled}")
                        expected = (alias == authored or (not alias and scale != 2)) and (not disabled or scale >= 4)
                        with self.subTest(scale=scale, authored=authored, alias=alias, disabled=disabled):
                            report = compare.run(trace, trace, require_dynamic=True)
                            self.assertEqual(expected, not report["failures"])
        # A second Play with an impossible downgrade must fail even after a good first Play.
        bad = good + "\n" + self.play.replace("play_disable_alias=0", "play_disable_alias=1")
        self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])

    def test_play_scale_is_required_and_compared_in_strict_replay(self):
        good = self.trace(self.start, self.done, self.refresh, self.play)
        for replacement in ("", "play_scale=0", "play_scale=3", "play_scale=01", "play_scale=1 play_scale=1"):
            bad = good.replace("play_scale=1", replacement)
            with self.subTest(value=replacement):
                self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])
        changed = good.replace("play_scale=1", "play_scale=2")
        self.assertTrue(compare.run(changed, changed, require_dynamic=True)["failures"])
        self.assertEqual("differs", compare.run(good, changed, require_dynamic=True)["verdict"])

    def test_a_dark_frame_loaded_after_the_measurement_makes_the_binding_invalid(self):
        # The id is seeded per process, so it is compared in the player and never written into the digest of two arms.
        _, replay, _ = self._grade_bindings()
        check = " ".join(replay.split())
        self.assertIn("if( live.rawFixesEnabled() && live.darkFrameEnabled() == 1 "
                      "&& DynamicLookAssistSampler::darkFrameId( m_pMlvObject ) != m_sampledDarkFrame ) "
                      'return QStringLiteral("invalid");', check)
        self.assertEqual(1, check.count("darkFrameId("))
        with open(os.path.join(_ROOT, "platform", "qt", "MainWindow.cpp"), encoding="utf-8") as stream:
            source = " ".join(stream.read().split())
        self.assertEqual(1, source.count("m_sampledDarkFrame = "))
        landing = source.split("m_sampledDarkFrame = launchDarkFrame;", 1)
        self.assertIn("const auto launchDarkFrame = job.liveDarkFrame;", landing[0])
        self.assertIn(".arg( dynamicReplayBinding( &launchCalibration ) )", landing[1])
        invalid = self.play.replace("binding_sha256=" + "c" * 64, "binding_sha256=invalid")
        self.assertTrue(self._failures(self.start, self.done, self.refresh, invalid))

    def test_play_scale_comes_from_the_applied_dual_iso_policy(self):
        with open(os.path.join(_ROOT, "platform", "qt", "MainWindow.cpp"), encoding="utf-8") as stream:
            source = stream.read()
        evidence, policy = source.split("const auto replayEvidence =", 1)[1].split(
            "void MainWindow::applyEffectiveDualIsoPlaybackSettings(", 1)
        policy = policy.split("const bool changed =", 1)[0]
        self.assertIn(" play_scale=%10", evidence)
        self.assertIn(".arg( m_dualIsoPlaybackPolicyScale )", evidence)
        self.assertIn("const int effectiveScale = effectivePlaybackScaleFactorForRequest();", policy)
        self.assertIn("m_dualIsoPlaybackPolicyScale = effectiveScale;", policy)
        self.assertIn("effectiveScale );", policy)
        self.assertIn("scaleGate = ( effectiveScale >= 4 )", policy)

    def test_default_comparison_cannot_hide_early_play_with_a_separator(self):
        ordinary = line("00.000", "0x1", "ordinary", "ok=1")
        for sep in ("\n", "\r\n", "\r", "\v", "\f", "\x1c", "\x1d", "\x1e", "\x85", "\u2028", "\u2029"):
            with self.subTest(separator=sep):
                early = ordinary + sep + arm(play_first=True)
                self.assertTrue(compare.run(early, early)["failures"])
                normal = ordinary + sep + arm()
                self.assertEqual(sep in ("\n", "\r\n"), not compare.run(normal, normal)["failures"])

    def test_record_separator_cannot_hide_a_complete_dynamic_off(self):
        first = "[2026-11-05T10:39:10.951Z] [INFO] [0x1] ordinary message"
        off = line("10.952", "0x1", "look_assist.dynamic.toggle", "checked=0 look_assist_enabled=1 frame=0")
        for sep in ("\n", "\r\n", "\r", "\v", "\f", "\x1c", "\x1d", "\x1e", "\x85", "\u2028", "\u2029"):
            with self.subTest(separator=sep):
                trace = self.trace(self.start, self.done, self.refresh, first + sep + off, self.play)
                self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])

    def test_refresh_fields_use_physical_log_records(self):
        for sep in ("\v", "\f", "\x85", "\u2028", "\u2029", "\r"):
            broken = self.trace(self.start, self.done, self.refresh + sep + "reason=look-assist-dynamic-off", self.play)
            self.assertTrue(compare.run(broken, broken, require_dynamic=True)["failures"])
        good = self.trace(self.start, self.done, self.refresh, self.play).replace("\n", "\r\n")
        self.assertFalse(compare.run(good, good, require_dynamic=True)["failures"])

    def test_playback_changes_require_a_fresh_sample(self):
        for reason in ("playback-scale-factor-change", "playback-quality-mode-change"):
            change = self.refresh.replace("look-assist-dynamic-ready", reason)
            self.assertIn(reason, change)
            for parts in ((self.start, change, self.done, self.refresh),
                          (self.start, self.done, self.refresh, change)):
                trace = self.trace(*parts, self.play)
                self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])

    def test_open_generation_fits_unsigned_64_bits(self):
        trace = self.trace(self.start, self.done, self.refresh, self.play)
        for value in (2**64 - 1, 2**64):
            changed = trace.replace("open_generation=3", f"open_generation={value}")
            result = compare.run(changed, changed, require_dynamic=True)
            self.assertEqual(bool(result["failures"]), value == 2**64)

    def test_strict_completion_needs_a_non_anchor_sample(self):
        done = completion("0:0:6000:0")
        for last in (0, 1):
            start = self.start.replace("anchor=30", "anchor=0").replace("cut_out=90", f"cut_out={last}")
            trace = self.trace(start, done, self.refresh, self.play.replace("cut_out=91", f"cut_out={last + 1}"))
            self.assertEqual(bool(compare.run(trace, trace, require_dynamic=True)["failures"]), last == 0)

    def test_runtime_iso_setting_overrides_must_match_even_when_selected_controls_match(self):
        good = self.trace(self.start, self.done, self.refresh, self.play)
        for token in ("play_raw=1", "play_iso=1", "play_interp=0", "play_alias=0",
                      "play_fullres=1", "play_force_mean=1", "play_disable_alias=0"):
            key = token.split("=")[0]
            with self.subTest(key=key):
                changed = good.replace(token, key + ("=1" if token.endswith("0") else "=0"))
                self.assertEqual("differs", compare.run(good, changed, require_dynamic=True)["verdict"])
                for value in ("", key + "=3", token + " " + token):
                    bad = good.replace(token, value)
                    self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])

    def test_reject_active_refresh_or_interrupted_play(self):
        parts = self.toggle, self.toggled, self.trigger, self.triggered
        for refresh in (self.refresh.replace("play_checked=0", value)
                        for value in ("", "play_checked=1", "play_checked=0 play_checked=1")):
            trace = self.trace(self.start, self.done, refresh, self.play)
            self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])
        for event in parts:
            stop = event.replace("checked=1", "checked=0")
            for i in range(1, 4):
                with self.subTest(event=event, i=i):
                    trace = self.trace(self.start, self.done, self.refresh, *parts[:i], stop, *parts[i:])
                    self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])
            for broken in ((event, self.done, self.refresh, self.play),
                           (self.done, self.refresh, *(part for part in parts if part != event))):
                trace = self.trace(self.start, *broken)
                self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])
        trace = self.trace(self.start, self.done, self.refresh, *parts, *(
            event.replace("checked=1", "checked=0") for event in parts), *parts)
        self.assertFalse(compare.run(trace, trace, require_dynamic=True)["failures"])

    def trace(self, *events):
        return "\n".join((arm().rsplit("\n", 2)[0],) + events)

    def test_play_must_finish_on_the_refreshed_position(self):
        for play in (self.toggle, self.triggered, self.play.replace("action_checked=1", "action_checked=0"),
                     self.play + " checked=1", self.play.replace("reason=no_audio", "reason=no_audio position=0"),
                     self.toggle + "\n" + self.triggered.replace("position=0", "position=1")):
            with self.subTest(play=play):
                trace = self.trace(self.start, self.done, self.refresh, play)
                self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])
        wrapped = self.trace(self.start, self.done, self.refresh.replace("position=0", "position=90"),
                             self.toggle.replace("position=0", "position=90"), self.triggered)
        self.assertTrue(compare.run(wrapped, wrapped, require_dynamic=True)["failures"])

    def test_receipt_reload_cancels_a_previous_refresh(self):
        for event in ("look_assist.setSliders.begin", "look_assist.setSliders.end"):
            change = line("10.952", "0x1", event, "enabled=0 baseline_valid=0 frame=0")
            trace = self.trace(self.start, self.done, self.refresh, change, self.play)
            self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])

    def test_other_log_lines_invalidate_only_affected_clock_intervals(self):
        for stamp, expected in (("07.500", None), ("09.500", 1850)):
            other = f"[2026-11-05T10:39:{stamp}Z] [INFO] [0x1] other-message"
            trace = self.trace(self.start, other, self.done, self.refresh, self.play)
            report = compare.run(trace, trace, require_dynamic=True)
            self.assertEqual("identical", report["verdict"])
            self.assertEqual(expected, report["control"]["dynamic_ms"])
            self.assertIsNotNone(report["control"]["result_gap_ms"])

    def test_dynamic_off_invalidates_the_refresh_until_a_new_curve_lands(self):
        off = line("10.952", "0x1", "look_assist.dynamic.toggle", "checked=0 look_assist_enabled=1 frame=0")
        cleared = self.refresh.replace("dynamic-ready", "dynamic-off")
        for change in ((off,), (cleared,), (off, cleared)):
            with self.subTest(change=change):
                trace = self.trace(self.start, self.done, self.refresh, *change, self.play)
                self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])
        replay = self.trace(self.start, self.done, self.refresh, off, cleared,
                            self.start, self.done, self.refresh, self.play)
        self.assertEqual("identical", compare.run(replay, replay, require_dynamic=True)["verdict"])

    def test_invalid_event_selectors_cannot_hide_play_or_refresh(self):
        for extra in (self.play + " checked=0", self.play.replace("checked=1", "checked=true"),
                      self.play.replace("event=play", "event=other event=play"),
                      self.play.replace("checked=1", ""), self.refresh + " reason=other",
                      self.refresh.replace("reason=look-assist-dynamic-ready", "reason=")):
            with self.subTest(extra=extra):
                trace = self.trace(self.start, extra, self.done, self.refresh, self.play)
                self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])

    def test_invalid_ranges_and_unloaded_play_fail_even_if_identical(self):
        good = self.trace(self.start, self.done, self.refresh, self.play)
        for src, dst in (("dual_iso_fullres=1", "dual_iso_fullres=2"), ("dual_iso_interp=0", "dual_iso_interp=-1"),
                         ("dual_iso_mode=1", "dual_iso_mode=3"), ("scale_request=1", "scale_request=3"),
                         ("anchor=30", "anchor=-1"), ("anchor=30", "anchor=91"), ("cut_out=90", "cut_out=-1"),
                         ("keyframes=4", "keyframes=49"), ("position=0", "position=2147483648"),
                         ("position=0", "position=91"), ("checked=1 file_loaded=1", "checked=1 file_loaded=0"),
                         ("checked=1 file_loaded=1", "checked=1"), ("cut_out=91", "cut_out=90")):
            with self.subTest(dst=dst):
                trace = good.replace(src, dst)
                self.assertNotEqual(trace, good)
                self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])

    def test_clock_rollback_inside_each_interval_discards_only_affected_times(self):
        step = line("08.900", "0x1", "frame_refresh.request", "reason=other reset_current=1 file_loaded=1 position=0")
        trace = self.trace(self.start, step, self.done, self.refresh, self.play)
        report = compare.run(trace, trace, require_dynamic=True)
        self.assertEqual("identical", report["verdict"])
        self.assertIsNone(report["control"]["dynamic_ms"])
        self.assertIsNotNone(report["control"]["result_gap_ms"])
        rows = compare.parse_log(arm())
        at = next(i for i,row in enumerate(rows) if row[2] == "look_assist.apply.result")
        rows.insert(at, (0, "2026-11-05T10:39:00.000Z", "other", {}))
        self.assertIsNone(compare.measures(rows)["result_gap_ms"])
        self.assertIsNone(compare.measures(rows)["toggle_gap_ms"])

    def test_anchor_and_trim_must_both_describe_slider_values(self):
        for key, initial, limit in (("exp", "0", 400), ("temp", "6000", 10000), ("tint", "0", 100)):
            start = self.start.replace(f"{key}={initial}", f"{key}={limit}")
            measured = completion("0:370:6000:0;90:400:5900:0") if key == "exp" else self.done
            for delta in (0, 1):
                done = measured.replace(f"trim_{key}=0", f"trim_{key}={delta}")
                trace = self.trace(start, done, self.refresh, self.play)
                with self.subTest(key=key, delta=delta):
                    failures = compare.run(trace, trace, require_dynamic=True)["failures"]
                    self.assertEqual(bool(delta), bool(failures))
            start = self.start.replace(f"{key}={initial}", f"{key}={limit + 1}")
            done = measured.replace(f"trim_{key}=0", f"trim_{key}=-1")
            trace = self.trace(start, done, self.refresh, self.play)
            self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])

    def test_clock_rollback_invalidates_timing_without_changing_log_order(self):
        trace = self.trace(self.start, self.done.replace("10.950", "07.100"), self.refresh, self.play)
        report = compare.run(trace, trace, require_dynamic=True)
        self.assertEqual("identical", report["verdict"])
        self.assertIsNone(report["control"]["dynamic_ms"])
        self.assertIsNone(compare._gap_ms("2026-12-13T10:00:05.000-06:00", "2026-12-13T10:00:03.000-06:00"))
        self.assertEqual(0, compare._gap_ms("2026-12-13T10:00:05.000-06:00", "2026-12-13T16:00:05.000Z"))

    def test_dynamic_must_finish_before_play(self):
        start, done, refresh, play = self.start, self.done, self.refresh, self.play
        good = self.trace(start, done, refresh, play)
        report = compare.run(good, good, require_dynamic=True)
        self.assertEqual("identical", report["verdict"])
        self.assertEqual(1850, compare.measures(compare.parse_log(good))["dynamic_ms"])
        restart = line("11.100", "0x1", "look_assist.setSliders.frame_ready_apply", "analysis_frame=0")
        for events in ((start, done, refresh, play, restart), (start, done, refresh, play, start, done, refresh),
                       (play,), (start, play), (done, refresh, play), (start, play, done),
                       (start, done, refresh, start, play), (start, done), (start, done, refresh, play, start),
                       (start, done.replace("keyframes=4", "keyframes=0"), refresh, play),
                       (start, done.replace("dynamic=1", "dynamic=0"), refresh, play),
                       (start, done, refresh.replace("file_loaded=1", "file_loaded=0"), play),
                       (start, done, play), (start, refresh, done, play), (start, done, play, refresh),
                       (start, done, refresh.replace("dynamic-ready", "other"), play),
                       (start, done, refresh.replace("reset_current=1", "reset_current=0"), play),
                       (start.replace("anchor=30", ""), done, refresh, play),
                       (start, done.replace("trim_temp=0", ""), refresh, play)):
            with self.subTest(events=events):
                trace = self.trace(*events)
                self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])

    def test_strict_replays_match_sampling_inputs_and_results(self):
        good = self.trace(self.start, self.done, self.refresh, self.play)
        for field in ("anchor=30", "cut_out=90", "temp=6000", "keyframes=4", "trim_tint=0", "position=0"):
            with self.subTest(field=field):
                other = good.replace(field, field + "1")
                self.assertEqual("identical", compare.run(good, other)["verdict"])
                self.assertEqual("differs", compare.run(good, other, require_dynamic=True)["verdict"])
        # A well-formed record of another measurement: one more key, or the same count with one other value.
        for keys in (self.four_keys.replace(";90:", ";75:25:5750:1;90:"), self.four_keys.replace("0:0:6000:0", "0:20:6000:0", 1)):
            with self.subTest(keys=keys):
                other = self.trace(self.start, completion(keys), self.refresh, self.play)
                self.assertFalse(compare.run(other, other, require_dynamic=True)["failures"])
                self.assertEqual("differs", compare.run(good, other, require_dynamic=True)["verdict"])

    def test_strict_replay_binds_first_play_to_refresh_in_each_arm(self):
        for refresh, play in ((120, 45), (0, 1), (-1, -1)):
            with self.subTest(refresh=refresh, play=play):
                trace = self.trace(self.start, self.done,
                                   self.refresh.replace("position=0", f"position={refresh}"),
                                   self.play.replace("position=0", f"position={play}"))
                self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])
        trace = self.trace(self.start, self.done, self.refresh, self.play).replace("position=0", "position=45")
        self.assertEqual("identical", compare.run(trace, trace, require_dynamic=True)["verdict"])

    def test_strict_replay_binds_private_job_receipt_and_landed_curve(self):
        good = self.trace(self.start, self.done, self.refresh, self.play)
        for key, before, after in (("raw_fixes_enabled", "1", "0"),
                                   ("inputs_sha256", "a" * 64, "c" * 64),
                                   ("curve_sha256", digest(self.four_keys), "d" * 64)):
            field = key + "=" + before
            with self.subTest(key=key):
                other = good.replace(field, key + "=" + after)
                self.assertEqual("differs", compare.run(good, other, require_dynamic=True)["verdict"])
                for replacement in ("", key + "=2", field + " " + field):
                    bad = good.replace(field, replacement)
                    self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])

    def test_strict_replay_rejects_contradictory_curve_records(self):
        changed = self.four_keys.replace("0:0:6000:0", "0:100:6000:0", 1)
        for label, bad_done in (("stale_digest", completion(changed, curve_sha256=digest(self.four_keys))),
                                ("off_cut_count_mismatch", completion(self.four_keys, keys="999:0:6000:0",
                                                                      measured_keys="999:0:6000:0")),
                                ("wrong_singleton_anchor", completion("0:0:6000:0")),
                                ("missing_keys", completion(self.four_keys, keys=None)),
                                ("missing_measured_keys", completion(self.four_keys, measured_keys=None)),
                                ("diverged_measured_curve", completion(self.four_keys, keys=changed)),
                                ("live_trim_zero_changed", completion(self.four_keys, keys=changed, curve_source="live_trim")),
                                ("unknown_curve_source", completion(self.four_keys, keys=changed, curve_source="unknown")),
                                ("omitted_curve_source", completion(self.four_keys, keys=changed, curve_source=None)),
                                ("wrong_measured_dynamic_without_count",
                                 completion(self.four_keys, measured_keyframes=None, measured_dynamic=0))):
            with self.subTest(case=label):
                trace = self.trace(self.start, bad_done, self.refresh, self.play)
                self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])

    def test_strict_replay_accepts_spanning_saved_edit_on_short_cut(self):
        # sol r40 #2: cut 30..31 with saved keys 0;15;60 spans the cut (LookAssistLifecyclePolicy.h:273-304).
        start = self.start.replace("cut_in=0 cut_out=90 anchor=30", "cut_in=30 cut_out=31 anchor=30")
        measured = "30:0:6000:0;31:1:6000:0"
        saved = "0:0:6000:0;15:1:6000:0;60:2:6000:0"
        refresh = self.refresh.replace("position=0", "position=30")
        play = (self.play.replace("position=0", "position=30")
                         .replace("cut_in=1 cut_out=91", "cut_in=31 cut_out=32"))

        def replay(keys, **changed):
            values = {"keys": keys, "keyframes": len(keys.split(";")), "curve_source": "saved_edit", **changed}
            return self.trace(start, completion(measured, **values), refresh, play)

        trace = replay(saved)
        self.assertEqual("identical", compare.run(trace, trace, require_dynamic=True)["verdict"])
        # The other arm keeps another edit, or none: both records are good and the looks differ.
        for other in (replay(saved.replace("60:2:", "60:3:")), self.trace(start, completion(measured), refresh, play)):
            self.assertFalse(compare.run(other, other, require_dynamic=True)["failures"])
            self.assertEqual("differs", compare.run(trace, other, require_dynamic=True)["verdict"])
        # curveSpansCut at each edge of the cut 30..31, for two keys.
        for first, last in itertools.product((0, 29, 30, 31), (30, 31, 32, 60)):
            if first < last:
                keys = f"{first}:0:6000:0;{last}:2:6000:0"
                with self.subTest(keys=keys):
                    kept = replay(keys)
                    self.assertEqual(first < 31 and last > 30,
                                     not compare.run(kept, kept, require_dynamic=True)["failures"])
        # The measurement under a kept edit is checked like any other, and so is the record of the edit itself.
        long_curve = ";".join(f"{frame}:0:6000:0" for frame in range(257))
        for bad in (replay("0:0:6000:0;29:2:6000:0"), replay("30:0:6000:0", dynamic=0), replay(measured), replay(long_curve),
                    replay(saved, curve_sha256=digest(measured)), replay(saved, keyframes=2),
                    replay(saved, measured_keys="30:0:6000:0", measured_keyframes=1),
                    replay(saved, measured_keys="31:0:6000:0", measured_keyframes=1, measured_dynamic=0),
                    replay(saved, inputs_sha256="d" * 64), replay(saved, trim_exp=None)):
            self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])
        longest = replay(long_curve.rsplit(";", 1)[0])
        self.assertFalse(compare.run(longest, longest, require_dynamic=True)["failures"])

    def test_strict_replay_only_accepts_whole_field_names(self):
        good = self.trace(self.start, self.done, self.refresh, self.play)
        for key, value in (("dual_iso_mode", "1"), ("position", "0"), ("anchor", "30")):
            for malformed in (value + "_0", "+" + value, value + " " + key + "=" + value):
                with self.subTest(key=key, malformed=malformed):
                    bad = good.replace(key + "=" + value, key + "=" + malformed)
                    self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])
        for prefix in ("x", "0", "other.", "-", "!"):
            for key in ("dual_iso_mode", "inputs_sha256", "curve_sha256", "raw_fixes_enabled"):
                with self.subTest(prefix=prefix, key=key):
                    bad = good.replace(key + "=", prefix + key + "=")
                    self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])

    def test_strict_replay_requires_matching_raw_inputs(self):
        good = self.trace(self.start, self.done, self.refresh, self.play)
        for field in ("dual_iso_mode=1", "dual_iso_interp=0", "dual_iso_alias_map=0",
                      "dual_iso_fullres=1", "scale_request=1", "quality_mode=4", "receipt_supplied=0"):
            key = field.split("=")[0]
            with self.subTest(field=field):
                changed = good.replace(field, key + ("=2" if field.endswith("1") else "=1"))
                self.assertEqual("identical", compare.run(good, changed)["verdict"])
                self.assertEqual("differs", compare.run(good, changed, require_dynamic=True)["verdict"])
                for replacement in ("", key + "=bad", key + "=0 " + field):
                    broken = good.replace(field, replacement)
                    self.assertTrue(compare.run(broken, broken, require_dynamic=True)["failures"])
        gpu = good.replace("gpu16_preview_active=1", "gpu16_preview_active=0")
        self.assertEqual("identical", compare.run(good, gpu, require_dynamic=True)["verdict"])

    def test_partial_pass_or_changed_play_binding_is_not_a_completed_replay(self):
        for done in (self.done, self.single):
            for before, after in (("measured=1", ""), ("measured=1", "measured=0"),
                                  ("binding_sha256=" + "c"*64, "binding_sha256=" + "d"*64),
                                  ("open_generation=3", "open_generation=4"), ("open_generation=3", "")):
                with self.subTest(before=before, after=after, done=done):
                    trace = self.trace(self.start, done.replace(before, after), self.refresh, self.play)
                    self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])
        good = self.trace(self.start, self.done, self.refresh, self.play)
        reopened = good.replace("open_generation=3", "open_generation=7")
        self.assertEqual("identical", compare.run(good, reopened, require_dynamic=True)["verdict"])
        edited = good.replace("binding_sha256=" + "c"*64, "binding_sha256=" + "d"*64)
        self.assertEqual("differs", compare.run(good, edited, require_dynamic=True)["verdict"])

    def test_strict_rejects_impossible_raw_levels_and_overwritten_look_fields(self):
        good = self.trace(self.start, self.done, self.refresh, self.play)
        for before, after in (("raw_white=16200", "raw_white=-2147483648"), ("raw_black=20470", "raw_black=655351"),
                              ("final_temp=5808", "final_temp=4700 final_temp=5808"),
                              ("contrast=34", "contrast=99 contrast=34")):
            with self.subTest(after=after):
                trace = good.replace(before, after)
                self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])

    def test_the_line_the_player_writes_is_read_whole(self):
        # The format comes from the source, so a renamed, reordered or miscounted field fails here.
        with open(os.path.join(_ROOT, "platform", "qt", "MainWindow.cpp"), encoding="utf-8") as handle:
            source = handle.read()
        call = source.split('QStringLiteral("look_assist.dynamic.sample_complete"),', 1)[1].split(" );\n", 1)[0]
        form = "".join(re.findall(r'"([^"]*%\d[^"]*)"', call))
        keys = "0:10:6000:0;90:-20:5800:-3"
        values = {"keyframes": "2", "dynamic": "1", "curve_source": "measured", "measured_keyframes": "2",
                  "measured_dynamic": "1", "trim_exp": "0", "trim_temp": "0", "trim_tint": "0", "keys": keys,
                  "measured_keys": keys, "curve_sha256": digest(keys), "measured": "1", "binding_sha256": "c" * 64,
                  "open_generation": "3", "inputs_sha256": "a" * 64,
                  "raw_black": "20470", "raw_white": "16200", "chroma_smooth": "0"}
        fields = re.findall(r"(\S+)=%(\d+)", form)
        self.assertEqual([(key, str(at)) for at, key in enumerate(values, 1)], fields)
        self.assertEqual(len(values), len(re.findall(r"(?m)^\s*\.arg\(", call)))
        # The reader knows these names, and the one that the player adds only when it is needed.
        self.assertEqual((*values, "trim_ranges"), compare._COMPLETE_FIELDS)
        self.assertTrue(call.endswith("+ trimStops"))
        self.assertEqual(1, source.count('QStringLiteral(" trim_ranges=")'))

        def done(**changed):
            text = " ".join(f"{key}={value}" for key, value in {**values, **changed}.items())
            return self.trace(self.start, sampler_line(keys),
                              line("10.950", "0x1", "look_assist.dynamic.sample_complete", text), self.refresh, self.play)

        good = done()
        self.assertEqual("identical", compare.run(good, good, require_dynamic=True)["verdict"])
        moved = "0:15:6000:0;90:-15:5800:-3"
        trimmed = done(curve_source="live_trim", trim_exp="5", keys=moved, curve_sha256=digest(moved))
        self.assertFalse(compare.run(trimmed, trimmed, require_dynamic=True)["failures"])
        self.assertEqual("differs", compare.run(good, trimmed, require_dynamic=True)["verdict"])
        for changed in ({"measured": "0"}, {"curve_source": "saved_edit"}):
            with self.subTest(changed=changed):
                bad = done(**changed)
                self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])

    def test_stable_clip_can_finish_with_one_keyframe(self):
        trace = self.trace(self.start, self.single, self.refresh, self.play)
        self.assertEqual("identical", compare.run(trace, trace, require_dynamic=True)["verdict"])

    def _keyed(self, exp=0, **changed):
        """The player's completion line for a trim of +5 exposure, with some fields changed; None leaves one out."""
        start = self.start.replace("exp=0", f"exp={exp}")
        values = {"curve_source": "live_trim", "trim_exp": "5", "keys": "0:10:6000:0;90:-20:5800:-3",
                  "measured_keys": "0:5:6000:0;90:-25:5800:-3", **changed}
        return self.trace(start, completion("0:10:6000:0;90:-20:5800:-3", **values), self.refresh, self.play)

    def _failures(self, *events):
        trace = self.trace(*events)
        return compare.run(trace, trace, require_dynamic=True)["failures"]

    def test_a_measured_curve_is_its_anchor_or_reaches_both_ends_of_the_cut(self):
        for frame in (0, 29, 30, 31, 90):
            with self.subTest(frame=frame):
                failures = self._failures(self.start, completion(f"{frame}:0:6000:0"), self.refresh, self.play)
                self.assertEqual(frame == 30, not failures)
        for first in (0, 1, 30):
            for last in (60, 89, 90):
                with self.subTest(first=first, last=last):
                    keys = f"{first}:0:6000:0;45:10:5900:0;{last}:30:5700:2"
                    failures = self._failures(self.start, completion(keys), self.refresh, self.play)
                    self.assertEqual((first, last) == (0, 90), not failures)

    def test_the_curve_digest_and_the_sampler_record_are_recomputed(self):
        other = self.four_keys.replace("0:0:6000:0", "0:100:6000:0", 1)
        for done in (completion(self.four_keys, curve_sha256="0" * 64),
                     completion(self.four_keys, curve_sha256=digest(other)),
                     completion(other, curve_sha256=digest(self.four_keys))):
            self.assertTrue(self._failures(self.start, done, self.refresh, self.play))
        record, landed = self.done.split("\n")
        for before, after in ((digest(self.four_keys), "f" * 64), (digest(self.four_keys), "none"),
                              ("mode=child", "mode=other"), ("mode=child ", ""), ("elapsed_ms=1840", "elapsed_ms=-1"),
                              ("fallback=none", "fallback=clip_changed"), ("fallback=none", "fallback="),
                              ("mode=child", "mode=child mode=child")):
            with self.subTest(after=after):
                self.assertIn(before, record)
                self.assertTrue(self._failures(self.start, record.replace(before, after), landed, self.refresh, self.play))
        for events in ((self.start, landed), (record, self.start, landed), (self.start, record, record, landed),
                       (self.start, landed, record)):
            self.assertTrue(self._failures(*events, self.refresh, self.play))
        here = record.replace("mode=child fallback=none", "mode=inprocess fallback=clip_changed")
        good = self.trace(self.start, self.done, self.refresh, self.play)
        retried = self.trace(self.start, here, landed, self.refresh, self.play)
        self.assertEqual("identical", compare.run(good, retried, require_dynamic=True)["verdict"])

    def test_a_worker_without_a_thread_or_memory_has_measured_nothing(self):
        # Adversary A4 on b718561c (LOOK-ASSIST-APPLY-79S-ON-MASTER-1), its literal input first: a failed sample that says it has a curve.
        record, landed = self.done.split("\n")
        for reason in ("no_thread", "no_memory"):
            with self.subTest(reason=reason):
                refused = record.replace("mode=child fallback=none", "mode=inprocess fallback=" + reason)
                self.assertTrue(self._failures(self.start, refused, landed, self.refresh, self.play))
                # What the player does write then. It lands nothing, and the next request can still give the curve.
                failed = refused.replace(digest(self.four_keys), "none")
                self.assertTrue(self._failures(self.start, failed, landed, self.refresh, self.play))
                self.assertEqual([], self._failures(self.start, failed, self.start, self.done, self.refresh, self.play))
                self.assertTrue(self._failures(self.start, refused, self.start, self.done, self.refresh, self.play))

    def test_a_sampler_record_names_a_reason_that_the_player_writes(self):
        # Adversary A4 on 8f1d9f9e, its literal inputs first: another spelling of no_thread was taken for another reason, one with a curve.
        # What the player writes is read from its source, so a reason that is added there and not here fails too.
        sources = []
        for name in ("DynamicLookAssistProcess.h", "DynamicLookAssistSampler.h"):
            with open(os.path.join(_ROOT, "platform", "qt", name), encoding="utf-8") as header:
                sources.append(header.read())
        child, sampler = sources
        written = set(re.findall(r'fallback\(QStringLiteral\("([a-z_]+)"\)\)', child))
        written |= set(re.findall(r'QStringLiteral\("([a-z_]+_timeout)"\)', child))
        written |= set(re.findall(r'QStringLiteral\( "([a-z_]+)" \)',
                                  "".join(re.findall(r"allback = [^;]*;", sampler))))
        self.assertEqual(written, set(compare._SAMPLER_REASONS))
        self.assertEqual(1, child.count('fallback(QStringLiteral("child_exit_%1").arg(child.exitCode()))'))
        record, landed = self.done.split("\n")

        def accepted(reason):
            named = record.replace("mode=child fallback=none", "mode=inprocess fallback=" + reason)
            return not self._failures(self.start, named, landed, self.refresh, self.play)

        for reason in ("NO_THREAD", "no_threadX", "no_thread\u200b"):
            with self.subTest(reason=ascii(reason)):
                self.assertFalse(accepted(reason))
        exits = {"child_exit_1", "child_exit_70", "child_exit_-1", "child_exit_-1073741819", "child_exit_2147483647"}
        good = written - {"no_thread", "no_memory"} | exits
        for reason in sorted(written | exits):
            others = {reason.upper(), reason.title(), reason.replace("_", "-"), reason.replace("_", "", 1), reason + "\u200b", "\ufeff" + reason}
            others |= {reason[:i] + c + reason[i:] for i in (0, len(reason) // 2, len(reason)) for c in "xX_-0."}
            others |= {reason[:i] + reason[i + 1:] for i in range(len(reason))}
            for other in sorted(others | {reason}):
                exit_code = re.fullmatch(r"child_exit_(-?[1-9][0-9]*)", other, re.ASCII)
                possible = other in good or bool(exit_code and -2**31 <= int(exit_code[1]) < 2**31)
                if accepted(other) != possible:
                    self.fail(f"{ascii(other)} accepted={not possible}")

    def test_the_completion_holds_the_fields_of_the_player_and_no_other_text(self):
        # Adversary A5 on b718561c, its two literal inputs first. trim_ranges may be missing, so any other spelling of it read as "none".
        ranges = "=-400:400;2000:6500;-100:100"
        short = self.start.replace("cut_in=0 cut_out=90 anchor=30", "cut_in=30 cut_out=31 anchor=30")
        edit = completion("30:0:6000:0;31:1:6000:0", keys="0:0:6000:0;60:2:6000:0", keyframes=2, curve_source="saved_edit")
        for start, done in ((self.start, self.single), (self.start, self.done), (short, edit)):
            refresh = self.refresh if start is self.start else self.refresh.replace("position=0", "position=30")
            play = self.play if start is self.start else self.play.replace("position=0", "position=30").replace(
                "cut_in=1 cut_out=91", "cut_in=31 cut_out=32")
            self.assertEqual([], self._failures(start, done, refresh, play))
            for text in ("Trim_ranges" + ranges, "trim_ranges", "TRIM_RANGES" + ranges, "trim-ranges" + ranges, "(trim_ranges" + ranges,
                         "trim_range" + ranges, "trim_ranges=", "768", "x=1"):
                with self.subTest(done=done, text=text):
                    self.assertTrue(self._failures(start, done + " " + text, refresh, play))
            # The exact name is for a curve of several keys. There the temperature went up to its end and came back.
            self.assertEqual(done is self.done, not self._failures(start, done + " trim_ranges" + ranges, refresh, play))

    def test_completion_and_play_belong_to_the_latest_request_and_the_raw_levels_shown(self):
        later = self.start.replace("a" * 64, "d" * 64).replace("09.100", "10.200")
        self.assertTrue(self._failures(self.start, later, self.done, self.refresh, self.play))
        self.assertFalse(self._failures(later, self.start, self.done, self.refresh, self.play))
        for value in (None, "", "a" * 63):
            self.assertTrue(self._failures(self.start, completion(self.four_keys, inputs_sha256=value), self.refresh, self.play))
        for before, after, shown in (("raw_black=20470", "raw_black=21000", "play_raw_black=20470"),
                                     ("raw_white=16200", "raw_white=16000", "play_raw_white=16200"),
                                     ("chroma_smooth=0", "chroma_smooth=2", "play_chroma=0")):
            state = line("10.960", "0x1", "gui_smoke.visual_state", visual().replace(before, after))
            with self.subTest(after=after):
                self.assertTrue(self._failures(self.start, self.done, self.refresh, state, self.play))
                # A change after the landing is not the grade that was measured, even when Play and the screen agree on it.
                played = self.play.replace(shown, shown.split("=")[0] + "=" + after.split("=")[1])
                self.assertTrue(self._failures(self.start, self.done, self.refresh, state, played))
                landed = completion(self.four_keys, **dict([after.split("=")]))
                self.assertFalse(self._failures(self.start, landed, self.refresh, state, played))
                self.assertTrue(self._failures(self.start, landed, self.refresh, self.play))
                for bad in ("", shown.split("=")[0] + "=x", shown + " " + shown):
                    self.assertTrue(self._failures(self.start, self.done, self.refresh, self.play.replace(shown, bad)))
                for bad in ("", before.split("=")[0] + "=x", before + " " + before):
                    done = self.done.replace(before, bad)
                    self.assertNotEqual(self.done, done)
                    self.assertTrue(self._failures(self.start, done, self.refresh, self.play))

    def test_a_measured_curve_holds_what_the_builder_gives(self):
        # One key is the anchor with its own exposure, and equal keys became that one key.
        for launched, measured in itertools.product((-400, 0, 5, 400), repeat=2):
            with self.subTest(launched=launched, measured=measured):
                start = self.start.replace("exp=0", f"exp={launched}")
                failures = self._failures(start, completion(f"30:{measured}:6000:0"), self.refresh, self.play)
                self.assertEqual(launched == measured, not failures)
        for middle in ("", "45:0:6000:0;"):
            for last, good in (("0:6000:0", False), ("1:6000:0", True), ("0:6010:0", True), ("0:6000:1", True)):
                with self.subTest(middle=middle, last=last):
                    failures = self._failures(self.start, completion(f"0:0:6000:0;{middle}90:{last}"), self.refresh, self.play)
                    self.assertEqual(good, not failures)

    def test_a_play_follows_a_stop_and_keeps_its_grade_until_it_has_started(self):
        good = (self.start, self.done, self.refresh, self.play)
        stop = "\n".join(line(*at, "checked=0 action_checked=0 position=5") for at in (
            ("11.100", "0x1", "play.toggled.begin"), ("11.100", "0x1", "play.toggled.end"),
            ("11.101", "0x1", "play.triggered.begin"), ("11.101", "0x1", "play.triggered.end")))
        self.assertTrue(self._failures(*good, self.play))
        self.assertFalse(self._failures(*good, stop, self.play))
        self.assertFalse(self._failures(*good, stop, *good))
        self.assertTrue(self._failures(*good, *good))          # sampled again while it still plays
        begun = [self.toggle, self.toggled, self.trigger]
        endings = [line("11.010", "0x1", event, body) for event, body in (
            ("look_assist.dynamic.toggle", "checked=0"), ("look_assist.toggle.begin", "checked=0"),
            ("look_assist.dynamic.toggle", "checked=1"), ("look_assist.toggle.begin", "checked=1"),
            ("look_assist.toggle.end", "checked=0"), ("look_assist.setSliders.begin", "row=0"),
            ("look_assist.setSliders.end", "row=0"), ("look_assist.setSliders.frame_ready_apply", "analysis_frame=0"),
            ("look_assist.toggle.frame_ready_apply", "analysis_frame=0"),
            ("look_assist.dynamic.sample_rejected", "reason=grade_changed"),
            ("frame_refresh.request", "reason=look-assist-dynamic-off"),
            ("frame_refresh.request", "reason=playback-scale-factor-change"),
            ("frame_refresh.request", "reason=playback-quality-mode-change"))] + [self.start]
        shown = line("11.011", "0x1", "gui_smoke.visual_state", visual())
        for count in (1, 2, 3):
            for ending in endings:
                with self.subTest(count=count, ending=ending):
                    cut_off = (self.start, self.done, self.refresh, *begun[:count], ending)
                    found = [f for f in self._failures(*cut_off, shown, *good) if "during the start of a Play" in f]
                    self.assertTrue(found)

    def test_generated_records_are_accepted_exactly_when_every_part_agrees(self):
        # The oracle knows how each record was made: it never reads the text the reader reads.
        rng = random.Random(1089)
        seen = {True: 0, False: 0}
        for number in range(400):
            last = rng.randrange(2, 5000)
            anchor = rng.randrange(0, last + 1)
            frames = [anchor] if rng.random() < 0.3 else sorted({0, last, *(rng.randrange(0, last + 1) for _ in range(3))})
            launched = rng.randrange(-300, 300)     # the exposure of the first key too; the others are at or near the bound
            keys = [[f, max(-399, min(399, launched + (rng.choice((-1, 1)) * rng.choice((0, 50, 100, 150, 199, 200, 200, 200, 200, 201)) if at else 0))),
                     rng.randrange(3000, 9000), rng.randrange(-50, 50)] for at, f in enumerate(frames)]
            told = [list(key) for key in keys]      # what the record says, against what was measured
            claimed = "a" * 64
            damage = rng.randrange(6)
            if damage == 1:
                told[rng.randrange(len(told))][rng.randrange(1, 4)] += rng.choice((-1, 1))
            elif damage == 2:
                told[-1][0] -= 1
            elif damage == 3:
                told[0][0] += 1
            elif damage == 4:
                claimed = "e" * 64
            legal = [key[0] for key in told] == sorted({key[0] for key in told}) and (
                told[0][:2] == [anchor, launched] if len(told) == 1 else (told[0][0], told[-1][0]) == (0, last)
                and max(abs(key[1] - launched) for key in told) <= 200)
            for sealed in (False, True):            # sealed: the digests were made again for the damaged keys
                text = ";".join(":".join(map(str, key)) for key in told)
                real = ";".join(":".join(map(str, key)) for key in keys)
                mark = digest(text if sealed else real)
                done = completion(text, curve_sha256=mark, inputs_sha256=claimed).replace(
                    "elapsed_ms=1840 curve_sha256=" + digest(text), "elapsed_ms=1840 curve_sha256=" + mark)
                start = self.start.replace("cut_out=90", f"cut_out={last}").replace(
                    "anchor=30 exp=0", f"anchor={anchor} exp={launched}")
                play = self.play.replace("cut_out=91", f"cut_out={last + 1}")
                expected = legal and claimed == "a" * 64 and (sealed or told == keys)
                with self.subTest(number=number, damage=damage, sealed=sealed):
                    self.assertEqual(expected, not self._failures(start, done, self.refresh, play))
                seen[expected] += 1
        self.assertGreater(min(seen.values()), 200)

    def test_delivered_keys_must_be_the_measured_keys_plus_the_trim(self):
        good = self._keyed()
        self.assertEqual("identical", compare.run(good, good, require_dynamic=True)["verdict"])
        for changed in ({"measured_keys": "0:20:6000:0;90:-25:5800:-3"},      # another measurement
                        {"measured_keys": ""}, {"measured_keys": "true"}, {"measured_keys": None},
                        {"keys": ""}, {"keys": "true"}, {"keys": None},
                        {"keys": "0:11:6000:0;90:-20:5800:-3"}, {"keys": "0:10:6000:0;90:-20:5800:-2"},
                        {"keys": "0:10:6010:0;90:-20:5800:-3"}, {"keys": "0:10:6000:0;89:-20:5800:-3"},
                        {"measured_keys": "0:5:6000:0;90:-25:5800:-3;"},
                        {"measured_keys": "0:+5:6000:0;90:-25:5800:-3"}, {"measured_keys": "0:05:6000:0;90:-25:5800:-3"},
                        {"measured_keys": "0:5:6000;90:-25:5800:-3"}, {"measured_keyframes": "3"},
                        {"measured_keyframes": None}, {"measured_dynamic": "0"}, {"measured_dynamic": None},
                        {"keyframes": "3"}, {"trim_exp": "6"}, {"trim_temp": "10"}, {"trim_tint": "1"},
                        {"curve_source": "measured"}, {"curve_source": "other"},
                        {"curve_source": None}):
            with self.subTest(changed=changed):
                bad = self._keyed(**changed)
                self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])

    def test_trims_that_stopped_at_the_end_of_a_slider_explain_the_keys(self):
        # Adversary A1 on 649990b4 (LOOK-ASSIST-APPLY-79S-ON-MASTER-1): exposure 100 -> 400 -> 100 before the curve landed. The sum is 0,
        # and the key of 200 stopped at 400 on its way.
        stopped = {"measured_keys": "0:100:6000:0;90:200:5900:0", "keys": "0:100:6000:0;90:100:5900:0", "trim_exp": "0",
                   "trim_ranges": "-400:100;2000:10000;-100:100"}
        good = self._keyed(100, **stopped)
        self.assertEqual("identical", compare.run(good, good, require_dynamic=True)["verdict"])
        for ranges in (None, "", "-400:100", "-400:100;2000:10000", "-400:99;2000:10000;-100:100", "-401:100;2000:10000;-100:100",
                       "100:-400;2000:10000;-100:100", "-400:100;1999:10000;-100:100", "-400:0100;2000:10000;-100:100",
                       "-400:100;2000:10000;-100:100;"):
            with self.subTest(ranges=ranges):
                bad = self._keyed(100, **{**stopped, "trim_ranges": ranges})
                self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])
        # The player leaves the ranges out when the sums say it all.
        for ranges in ("-400:400;2000:10000;-100:100", "-395:400;2000:10000;-100:100"):
            with self.subTest(ranges=ranges):
                bad = self._keyed(trim_ranges=ranges)
                self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])

        # Adversary A3 on ea16a3e6: a key where the slider was at the launch is never stopped, so it ends where the slider ends.
        for exposure, passes in ((100, True), (99, False), (101, True)):    # 101: from 100 to 399 and back
            with self.subTest(exposure=exposure):
                trace = self._keyed(100, **{**stopped, "keys": f"0:{min(100, exposure)}:6000:0;90:{exposure}:5900:0",
                                            "trim_ranges": f"-400:{exposure};2000:10000;-100:100"})
                self.assertEqual(passes, not compare.run(trace, trace, require_dynamic=True)["failures"])
        for ranges in ("101:400;2000:10000;-100:100", "-400:100;6001:10000;-100:100", "-400:100;2000:10000;-100:-1"):
            with self.subTest(ranges=ranges):
                ends = [[int(end) for end in pair.split(":")] for pair in ranges.split(";")]
                keys = [[min(high, max(low, value)) for value, (low, high) in zip(key, ends)] for key in ((100, 6000, 0), (200, 5900, 0))]
                trace = self._keyed(100, **{**stopped, "trim_ranges": ranges, "keys": ";".join(
                    ":".join(map(str, [frame] + key)) for frame, key in zip((0, 90), keys))})
                self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])

        # Any history of slider positions, against a curve that takes the steps one by one.
        numbers = random.Random(6499904)
        limits = ((-400, 400), (2000, 10000), (-100, 100))
        clamp = lambda value, limit: min(limit[1], max(limit[0], value))
        seen = {True: 0, False: 0}
        for number in range(300):
            measured = [(0, 100, 6000, 0), (90, numbers.randint(-100, 300), numbers.randint(2000, 10000), numbers.randint(-100, 100))]
            keys, sums, ranges = [list(key[1:]) for key in measured], [0, 0, 0], [list(limit) for limit in limits]
            for _ in range(numbers.randint(1, 4)):
                at = numbers.randrange(3)
                step = numbers.randint(*limits[at]) - (100, 6000, 0)[at] - sums[at]     # the launch values of the three sliders
                sums[at] += step
                ranges[at] = [clamp(end + step, limits[at]) for end in ranges[at]]
                for key in keys:
                    key[at] = clamp(key[at] + step, limits[at])
            whole = [[clamp(end + total, limit) for end in limit] for total, limit in zip(sums, limits)]
            text = [";".join(":".join(map(str, key)) for key in rows)
                    for rows in (measured, [(key[0], *moved) for key, moved in zip(measured, keys)])]
            hidden = ranges != whole
            trace = self._keyed(100, measured_keys=text[0], keys=text[1], trim_exp=str(sums[0]), trim_temp=str(sums[1]),
                                trim_tint=str(sums[2]), curve_source="measured" if text[0] == text[1] else "live_trim",
                                **({"trim_ranges": ";".join(f"{low}:{high}" for low, high in ranges)} if hidden else {}))
            with self.subTest(number=number):
                self.assertFalse(compare.run(trace, trace, require_dynamic=True)["failures"])
            seen[hidden] += 1
        self.assertGreater(min(seen.values()), 50)

    def test_the_one_key_of_a_constant_curve_has_no_trim_ranges(self):
        # Adversary A1 on 4c5c87b9 (LOOK-ASSIST-APPLY-79S-ON-MASTER-1), its literal input first. The player leaves the one key of such a
        # curve as it is, whatever the sliders did, and then writes no ranges and sums of 0.
        def failures(launched, key, told, **fields):
            start = self.start.replace("exp=0 temp=6000 tint=0", "exp={} temp={} tint={}".format(*launched))
            text = [":".join(map(str, (30, *values))) for values in (key, told)]
            done = completion(text[0], **{"keys": text[1], "curve_source": "measured" if key == told else "live_trim", **fields})
            return self._failures(start, done, self.refresh, self.play)

        self.assertTrue(failures((0, 6000, 0), (0, 7000, 0), (0, 6500, 0), trim_ranges="-400:400;2000:6500;-100:100"))
        numbers = random.Random(4587)
        limits = ((-400, 400), (2000, 10000), (-100, 100))
        clamp = lambda value, limit: min(limit[1], max(limit[0], value))
        seen = {"moved": 0, "still": 0}
        for number in range(300):
            launched = tuple(numbers.randint(*limit) for limit in limits)
            back = number % 3 == 0    # the key is where the sliders are, and they come back to it
            key = launched if back else (launched[0], *(numbers.randint(*limit) for limit in limits[1:]))
            sums, ranges, stepped = [0, 0, 0], [list(limit) for limit in limits], list(key)
            places = [(at, numbers.randint(*limits[at])) for at in numbers.choices(range(3), k=numbers.randint(1, 4))]
            for at, place in places + list(enumerate(launched)) * back:
                step = place - launched[at] - sums[at]
                sums[at] += step
                ranges[at] = [clamp(end + step, limits[at]) for end in ranges[at]]
                stepped[at] = clamp(stepped[at] + step, limits[at])
            told = {"trim_" + name: str(total) for name, total in zip(("exp", "temp", "tint"), sums)}
            stops = {"trim_ranges": ";".join(f"{low}:{high}" for low, high in ranges)}
            with self.subTest(number=number):
                self.assertFalse(failures(launched, key, key))
                self.assertTrue(failures(launched, key, tuple(stepped), **told, **stops))
                self.assertTrue(failures(launched, key, key, **stops))
            seen["still" if tuple(stepped) == key else "moved"] += 1
        self.assertGreater(min(seen.values()), 90)

    def test_keys_must_be_ordered_inside_the_cut_and_inside_the_sliders(self):
        for keys in ("90:5:6000:0;0:5:6000:0", "0:5:6000:0;0:5:6000:0", "0:5:6000:0;91:5:6000:0",
                     "-1:5:6000:0;90:5:6000:0", "0:401:6000:0;90:5:6000:0", "0:5:1999:0;90:5:6000:0",
                     "0:5:6000:101;90:5:6000:0"):
            with self.subTest(keys=keys):
                bad = self._keyed(keys=keys, measured_keys=keys, trim_exp="0", curve_source="measured")
                self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])
        for exp, edge in ((-200, "0:-400:2000:-100;90:0:10000:100"), (200, "0:0:2000:-100;90:400:10000:100")):
            good = self._keyed(exp, keys=edge, measured_keys=edge, trim_exp="0", curve_source="measured")
            self.assertEqual("identical", compare.run(good, good, require_dynamic=True)["verdict"])

    def test_a_measured_key_keeps_within_the_exposure_bound_of_its_anchor(self):
        # sol r42 A2. The builder never gives more than 200 around the launch exposure; a trim made meanwhile is not bounded.
        for launched, off, end in itertools.product((-400, -250, 0, 250, 400), (-201, -200, -199, 199, 200, 201), (0, 1)):
            value = launched + off
            if not -400 <= value <= 400:
                continue
            with self.subTest(launched=launched, off=off, end=end):
                keys = f"0:{(value, launched)[end]}:6000:0;90:{(launched, value)[end]}:5900:0"
                trace = self._keyed(launched, keys=keys, measured_keys=keys, trim_exp="0", curve_source="measured")
                self.assertEqual(abs(off) <= 200, not compare.run(trace, trace, require_dynamic=True)["failures"])
        trimmed = self._keyed(keys="0:300:6000:0;90:100:5800:-3", measured_keys="0:200:6000:0;90:0:5800:-3", trim_exp="100")
        self.assertFalse(compare.run(trimmed, trimmed, require_dynamic=True)["failures"])

    def test_a_name_given_twice_in_any_case_is_ambiguous(self):
        # sol r42 A5. The checker of the profile states reads names the same way.
        good = self.trace(self.start, self.done, self.refresh, self.play)
        self.assertFalse(compare.run(good, good, require_dynamic=True)["failures"])
        for field in ("dual_iso_mode=1", "raw_white=16200", "contrast=34", "exp=0", "elapsed_ms=1840", "measured=1", "trim_tint=0",
                      "reset_current=1", "play_checked=0", "action_checked=1", "play_scale=1", "final_temp=5808"):
            name, value = field.split("=")
            for other in (name.upper(), name.capitalize()):
                for doubled in (f"{field} {other}={value}", f"{other}=9 {field}"):
                    with self.subTest(doubled=doubled):
                        bad = good.replace(" " + field, " " + doubled)
                        self.assertNotEqual(good, bad)
                        failures = compare.run(bad, bad, require_dynamic=True)["failures"]
                        named = [set(text.rsplit(": ", 1)[1].split(", ")) for text in failures if " ambiguous " in text]
                        self.assertEqual([{name, other}] * 2, named, failures)
        selector = good.replace("reason=look-assist-dynamic-ready", "Event=other reason=look-assist-dynamic-ready")
        self.assertTrue(compare.run(selector, selector, require_dynamic=True)["failures"])
        # A route field of the visual state is no input of the look.
        route = good.replace("gpu16_preview_active=1", "gpu16_preview_active=1 GPU16_preview_active=0")
        self.assertFalse(compare.run(route, route, require_dynamic=True)["failures"])

    def test_a_toggle_in_either_direction_ends_the_readiness(self):
        # sol r42 A6. The player clears the curve on both, and logs the end of a switch-on after the new sample_start.
        begin, end = (line("10.952", "0x1", "look_assist.toggle." + part, "checked=1 frame=0") for part in ("begin", "end"))
        dynamic = line("10.952", "0x1", "look_assist.dynamic.toggle", "checked=1 look_assist_enabled=1 frame=0")
        stop = [self.toggle.replace("checked=1", "checked=0"), self.toggled.replace("checked=1", "checked=0")]
        for toggle in (begin, dynamic):
            with self.subTest(toggle=toggle):
                self.assertTrue(self._failures(self.start, self.done, self.refresh, toggle, self.play))
                self.assertTrue(self._failures(self.start, toggle, self.done, self.refresh, self.play))
                self.assertTrue(self._failures(self.start, self.done, self.refresh, self.play, *stop, toggle, self.play))
                self.assertFalse(self._failures(self.start, self.done, self.refresh, toggle,
                                                self.start, self.done, self.refresh, self.play))
        self.assertFalse(self._failures(begin, self.start, end, self.done, self.refresh, self.play))

    def test_only_a_whole_stop_ends_a_play(self):
        # sol r42 A6. Only the toggled handler stops: from its begin to its end, with no other Play event between them.
        begun, done, trigger, triggered = (event.replace("checked=1", "checked=0")
                                           for event in (self.toggle, self.toggled, self.trigger, self.triggered))
        good = (self.start, self.done, self.refresh, self.play)
        for order in itertools.chain.from_iterable(itertools.permutations((begun, done, trigger, triggered), n) for n in range(5)):
            whole = begun in order and done in order and order.index(done) == order.index(begun) + 1
            with self.subTest(order=[event.split("event=")[1].split()[0] for event in order]):
                self.assertEqual(whole, not self._failures(*good, *order, self.play))
        self.assertFalse(self._failures(*good, trigger, triggered))      # stops nothing, and nothing needs it to

    def test_the_clip_generation_and_the_elapsed_time_are_values_the_player_has(self):
        good = self.trace(self.start, self.done, self.refresh, self.play)
        for before, after, valid in (("open_generation=3", "open_generation=0", False), ("open_generation=3", "open_generation=1", True),
                                     ("elapsed_ms=1840", f"elapsed_ms={2**63 - 1}", True),
                                     ("elapsed_ms=1840", f"elapsed_ms={2**63}", False)):
            with self.subTest(after=after):
                trace = good.replace(before, after)
                self.assertEqual(valid, not compare.run(trace, trace, require_dynamic=True)["failures"])

    def test_a_trim_past_the_slider_end_stops_there(self):
        good = self._keyed(300, keys="0:400:6000:0;90:280:5800:-3", measured_keys="0:398:6000:0;90:275:5800:-3")
        self.assertEqual("identical", compare.run(good, good, require_dynamic=True)["verdict"])
        bad = self._keyed(300, keys="0:399:6000:0;90:280:5800:-3", measured_keys="0:398:6000:0;90:275:5800:-3")
        self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])
        # Two measurements that end at the same slider limit are still two measurements.
        other = self._keyed(300, keys="0:400:6000:0;90:280:5800:-3", measured_keys="0:399:6000:0;90:275:5800:-3")
        self.assertFalse(compare.run(other, other, require_dynamic=True)["failures"])
        self.assertEqual("differs", compare.run(good, other, require_dynamic=True)["verdict"])


if __name__ == "__main__":
    unittest.main()
