"""LOOK-ASSIST-CLIP-OPEN-GUI-BLOCK-1: the comparator that proves the analysis landed on the same look."""
import hashlib
import importlib.util
import os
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


class DynamicCompletionTests(unittest.TestCase):
    curve4 = "0:0:6000:0;30:10:6010:1;60:5:6020:0;90:0:6000:0"
    curve4_sha = hashlib.sha256(curve4.encode("utf-8")).hexdigest()
    curve1 = "30:0:6000:0"
    curve1_sha = hashlib.sha256(curve1.encode("utf-8")).hexdigest()
    start = line("09.100", "0x1", "look_assist.dynamic.sample_start",
                 "cut_in=0 cut_out=90 anchor=30 exp=0 temp=6000 tint=0 raw_fixes_enabled=1 inputs_sha256=" + "a" * 64)
    done = line("10.950", "0x1", "look_assist.dynamic.sample_complete",
                f"keyframes=4 dynamic=1 curve_source=measured measured_keyframes=4 measured_dynamic=1"
                f" trim_exp=0 trim_temp=0 trim_tint=0 keys={curve4} measured_keys={curve4}"
                f" curve_sha256={curve4_sha} measured=1 binding_sha256=" + "c" * 64 + " open_generation=3")
    refresh = line("10.951", "0x1", "frame_refresh.request",
                   "reason=look-assist-dynamic-ready reset_current=1 file_loaded=1 play_checked=0 position=0")
    toggle = line("11.000", "0x1", "play.toggled.begin", "checked=1 file_loaded=1 position=0 cut_in=1 cut_out=91")
    toggled = line("11.000", "0x1", "play.toggled.end", "checked=1 position=0")
    trigger = line("11.001", "0x1", "play.triggered.begin",
                   "checked=1 action_checked=1 file_loaded=1 position=0 cut_in=1 cut_out=91")
    triggered = line("11.001", "0x1", "play.triggered.end", "checked=1 reason=no_audio action_checked=1 position=0"
                     + " play_raw=1 play_iso=1 play_interp=0 play_alias=0 play_fullres=1"
                     + " play_force_mean=1 play_disable_alias=0 play_scale=1"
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
        curve0 = "0:0:6000:0"
        curve0_sha = hashlib.sha256(curve0.encode("utf-8")).hexdigest()
        done = (self.done.replace("keyframes=4 dynamic=1", "keyframes=1 dynamic=0")
                         .replace("measured_keyframes=4 measured_dynamic=1", "measured_keyframes=1 measured_dynamic=0")
                         .replace(f"keys={self.curve4}", f"keys={curve0}")
                         .replace(f"measured_keys={self.curve4}", f"measured_keys={curve0}")
                         .replace(self.curve4_sha, curve0_sha))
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
            for delta in (0, 1):
                done = self.done.replace(f"trim_{key}=0", f"trim_{key}={delta}")
                trace = self.trace(start, done, self.refresh, self.play)
                with self.subTest(key=key, delta=delta):
                    failures = compare.run(trace, trace, require_dynamic=True)["failures"]
                    self.assertEqual(bool(delta), bool(failures))
            start = self.start.replace(f"{key}={initial}", f"{key}={limit + 1}")
            done = self.done.replace(f"trim_{key}=0", f"trim_{key}=-1")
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
        for field in ("anchor=30", "cut_out=90", "temp=6000", "trim_tint=0", "position=0"):
            with self.subTest(field=field):
                other = good.replace(field, field + "1")
                self.assertEqual("identical", compare.run(good, other)["verdict"])
                self.assertEqual("differs", compare.run(good, other, require_dynamic=True)["verdict"])
        alt_curve = "0:0:6000:0;30:10:6010:1;60:5:6020:0;75:2:6010:0;90:0:6000:0"
        alt_sha = hashlib.sha256(alt_curve.encode("utf-8")).hexdigest()
        other_count = (good.replace("keyframes=4", "keyframes=5")
                           .replace("measured_keyframes=4", "measured_keyframes=5")
                           .replace(f"keys={self.curve4}", f"keys={alt_curve}")
                           .replace(f"measured_keys={self.curve4}", f"measured_keys={alt_curve}")
                           .replace(self.curve4_sha, alt_sha))
        self.assertEqual("differs", compare.run(good, other_count, require_dynamic=True)["verdict"])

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
                                   ("inputs_sha256", "a" * 64, "c" * 64)):
            field = key + "=" + before
            with self.subTest(key=key):
                other = good.replace(field, key + "=" + after)
                self.assertEqual("differs", compare.run(good, other, require_dynamic=True)["verdict"])
                for replacement in ("", key + "=2", field + " " + field):
                    bad = good.replace(field, replacement)
                    self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])
        alt_curve = "0:20:6000:0;30:10:6010:1;60:5:6020:0;90:0:6000:0"
        alt_sha = hashlib.sha256(alt_curve.encode("utf-8")).hexdigest()
        other_curve = (good.replace(f"keys={self.curve4}", f"keys={alt_curve}")
                           .replace(f"measured_keys={self.curve4}", f"measured_keys={alt_curve}")
                           .replace(self.curve4_sha, alt_sha))
        self.assertEqual("differs", compare.run(good, other_curve, require_dynamic=True)["verdict"])
        for replacement in ("", "curve_sha256=2", f"curve_sha256={self.curve4_sha} curve_sha256={self.curve4_sha}",
                            "curve_sha256=" + "d" * 64):
            bad = good.replace(f"curve_sha256={self.curve4_sha}", replacement)
            self.assertTrue(compare.run(bad, bad, require_dynamic=True)["failures"])

    def test_strict_replay_rejects_contradictory_curve_records(self):
        # 1. Changed canonical curve keeping the stale digest.
        changed_curve = "0:100:6000:0;30:10:6010:1;60:5:6020:0;90:0:6000:0"
        stale_digest = self.done.replace(f"keys={self.curve4}", f"keys={changed_curve}")
        # 2. Claimed keyframes=4 with off-cut singleton key frame 999.
        off_cut_curve = "999:0:6000:0"
        off_cut_sha = hashlib.sha256(off_cut_curve.encode("utf-8")).hexdigest()
        off_cut = (self.done.replace(f"keys={self.curve4}", f"keys={off_cut_curve}")
                            .replace(self.curve4_sha, off_cut_sha))
        # 3. Singleton measured_keys at frame 0 when anchor=30.
        wrong_anchor_curve = "0:0:6000:0"
        wrong_anchor_sha = hashlib.sha256(wrong_anchor_curve.encode("utf-8")).hexdigest()
        wrong_anchor = (self.done.replace("keyframes=4 dynamic=1", "keyframes=1 dynamic=0")
                                 .replace("measured_keyframes=4 measured_dynamic=1", "measured_keyframes=1 measured_dynamic=0")
                                 .replace(f"keys={self.curve4}", f"keys={wrong_anchor_curve}")
                                 .replace(f"measured_keys={self.curve4}", f"measured_keys={wrong_anchor_curve}")
                                 .replace(self.curve4_sha, wrong_anchor_sha))
        # 4. Omitted keys or measured_keys.
        missing_keys = self.done.replace(f"keys={self.curve4} ", "")
        missing_measured = self.done.replace(f"measured_keys={self.curve4} ", "")
        # 5. Claimed curve_source=measured when keys != measured_keys.
        diverged_measured = (self.done.replace(f" keys={self.curve4}", f" keys={changed_curve}")
                                      .replace(self.curve4_sha, hashlib.sha256(changed_curve.encode("utf-8")).hexdigest()))
        # 6. sol r40 #1: live_trim with zero trims and changed key, unknown/omitted curve_source,
        #    and measured_dynamic=0 with 4 measured keys and no measured_keyframes.
        live_trim_zero_changed = diverged_measured.replace("curve_source=measured", "curve_source=live_trim")
        unknown_source = diverged_measured.replace("curve_source=measured", "curve_source=unknown")
        omitted_source = diverged_measured.replace("curve_source=measured ", "")
        wrong_measured_dyn = (self.done.replace("measured_keyframes=4 ", "")
                                       .replace("measured_dynamic=1", "measured_dynamic=0"))
        for label, bad_done in (("stale_digest", stale_digest),
                                ("off_cut_count_mismatch", off_cut),
                                ("wrong_singleton_anchor", wrong_anchor),
                                ("missing_keys", missing_keys),
                                ("missing_measured_keys", missing_measured),
                                ("diverged_measured_curve", diverged_measured),
                                ("live_trim_zero_changed", live_trim_zero_changed),
                                ("unknown_curve_source", unknown_source),
                                ("omitted_curve_source", omitted_source),
                                ("wrong_measured_dynamic_without_count", wrong_measured_dyn)):
            with self.subTest(case=label):
                trace = self.trace(self.start, bad_done, self.refresh, self.play)
                self.assertTrue(compare.run(trace, trace, require_dynamic=True)["failures"])

    def test_strict_replay_accepts_spanning_saved_edit_on_short_cut(self):
        # sol r40 #2: cut 30..31 with saved keys 0;15;60 spans the cut (LookAssistLifecyclePolicy.h:273-304).
        start = self.start.replace("cut_in=0 cut_out=90 anchor=30", "cut_in=30 cut_out=31 anchor=30")
        measured = "30:0:6000:0;31:1:6000:0"
        saved = "0:0:6000:0;15:1:6000:0;60:2:6000:0"
        saved_sha = hashlib.sha256(saved.encode("utf-8")).hexdigest()
        done = (self.done.replace("keyframes=4 dynamic=1", "keyframes=3 dynamic=1")
                         .replace("curve_source=measured", "curve_source=saved_edit")
                         .replace("measured_keyframes=4 measured_dynamic=1", "measured_keyframes=2 measured_dynamic=1")
                         .replace(f" keys={self.curve4}", f" keys={saved}")
                         .replace(f" measured_keys={self.curve4}", f" measured_keys={measured}")
                         .replace(self.curve4_sha, saved_sha))
        refresh = self.refresh.replace("position=0", "position=30")
        play = (self.play.replace("position=0", "position=30")
                         .replace("cut_in=1 cut_out=91", "cut_in=31 cut_out=32"))
        trace = self.trace(start, done, refresh, play)
        self.assertEqual("identical", compare.run(trace, trace, require_dynamic=True)["verdict"])
        # Non-spanning saved_edit (ends before cut_in) is still rejected.
        bad_saved = "0:0:6000:0;29:2:6000:0"
        bad_done = (done.replace("keyframes=3 dynamic=1", "keyframes=2 dynamic=1")
                        .replace(f" keys={saved}", f" keys={bad_saved}")
                        .replace(saved_sha, hashlib.sha256(bad_saved.encode("utf-8")).hexdigest()))
        bad_trace = self.trace(start, bad_done, refresh, play)
        self.assertTrue(compare.run(bad_trace, bad_trace, require_dynamic=True)["failures"])

        # Valid live_trim matches measured_keys shifted by trims.
        trimmed = "0:10:6000:0;30:20:6010:1;60:15:6020:0;90:10:6000:0"
        trim_done = (self.done.replace("curve_source=measured", "curve_source=live_trim")
                              .replace("trim_exp=0", "trim_exp=10")
                              .replace(f" keys={self.curve4}", f" keys={trimmed}")
                              .replace(self.curve4_sha, hashlib.sha256(trimmed.encode("utf-8")).hexdigest()))
        trim_trace = self.trace(self.start, trim_done, self.refresh, self.play)
        self.assertEqual("identical", compare.run(trim_trace, trim_trace, require_dynamic=True)["verdict"])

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
        done1 = (self.done.replace("keyframes=4 dynamic=1", "keyframes=1 dynamic=0")
                          .replace("measured_keyframes=4 measured_dynamic=1", "measured_keyframes=1 measured_dynamic=0")
                          .replace(f"keys={self.curve4}", f"keys={self.curve1}")
                          .replace(f"measured_keys={self.curve4}", f"measured_keys={self.curve1}")
                          .replace(self.curve4_sha, self.curve1_sha))
        for done in (self.done, done1):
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

    def test_stable_clip_can_finish_with_one_keyframe(self):
        done = (self.done.replace("keyframes=4 dynamic=1", "keyframes=1 dynamic=0")
                         .replace("measured_keyframes=4 measured_dynamic=1", "measured_keyframes=1 measured_dynamic=0")
                         .replace(f"keys={self.curve4}", f"keys={self.curve1}")
                         .replace(f"measured_keys={self.curve4}", f"measured_keys={self.curve1}")
                         .replace(self.curve4_sha, self.curve1_sha))
        trace = self.trace(self.start, done, self.refresh, self.play)
        self.assertEqual("identical", compare.run(trace, trace, require_dynamic=True)["verdict"])


if __name__ == "__main__":
    unittest.main()
