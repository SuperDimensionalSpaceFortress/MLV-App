"""PLAYBACK-FRAME-HANDOFF-LAND-1: both log checkers against the lines the app's CURRENT source prints.

The other two test files use hand-written lines, which stay green when the app renames a field, moves an event or
adds a line. Here every line is built from the format string in platform/qt, so such a change fails a test before a
measured Play is spent on a log nothing can read. Text only: no player, device or media.
"""
import hashlib
from pathlib import Path
import re
import unittest

from tools.profiling import playback_handoffs as handoffs
from tools.profiling import playback_preparation as preparation
from tools.profiling.test_playback_handoffs import inspect, replay


QT = Path(__file__).resolve().parents[2] / "platform" / "qt"
PREFIX = "[2026-12-25T01:02:03.004Z] [INFO] [0x28ea0] "
NONCE = "0123456789abcdef" * 2
LITERAL = r'QStringLiteral\(\s*((?:"(?:[^"\\]|\\.)*"\s*)+)\)'


def source(name):
    return (QT / name).read_text(encoding="utf-8")


def joined(literals):
    parts = re.findall(r'"((?:[^"\\]|\\.)*)"', literals)
    return "".join(parts).replace('\\"', '"')


MAIN = source("MainWindow.cpp")
WINDOW = source("GpuDisplayWindow.cpp")
LOG_FIELD = source("LogLineField.h")
SMOKE_FORMATS = [joined(m[1]) for text in (MAIN, WINDOW) for m in re.finditer(LITERAL, text)
                 if joined(m[1]).startswith("playback_smoke.")]


def fill(template, values):
    """Replace each %N by the value named for its field. A checker's field that is gone from the format stays gone."""
    text = re.sub(r"(\w+)=(\"?)%\d+", lambda m: f"{m[1]}={m[2]}{values.get(m[1], 0)}", template)
    return re.sub(r"%\d+", "0", text)


def smoke(tag, **values):
    found = {f for f in SMOKE_FORMATS if re.match(rf"playback_smoke\.{tag} ", f)}
    if len(found) != 1:
        raise AssertionError(f"expected one format for playback_smoke.{tag}, found {len(found)}")
    return PREFIX + fill(found.pop(), {"session": 1, **values})


def smoke_joined(tag, **values):
    """A line the app puts together from one format string per field."""
    start = MAIN.index(f'QStringLiteral("playback_smoke.{tag} session=%1")')
    body = MAIN[start:MAIN.index("fields.join( QLatin1Char(' ') )", start)]
    parts = [joined(m[1]) for m in re.finditer(r"<< " + LITERAL, "<< " + body)]
    return PREFIX + fill(" ".join(part for part in parts if re.match(r"(?:playback_smoke\.)?\w+[ =]", part)), {"session": 1, **values})


def events(name):
    """Every format string logged for one interaction event, in source order."""
    return [joined(m[1]) for m in re.finditer(rf'QStringLiteral\("{re.escape(name)}"\),\s*{LITERAL}', MAIN)]


def event(name, which=0, **values):
    return PREFIX + "interaction_trace event=" + name + " " + fill(events(name)[which], values)


# What the app adds to both of its play.triggered.end lines when a keyframed look is active.
REPLAY = joined(re.search(r"const auto replayEvidence = .*?return " + LITERAL, MAIN, re.S)[1])


def with_fields(line, **values):
    """The line with these values in the fields the app prints there. A field is never added: a missing or doubled one fails here."""
    for name, value in values.items():
        line, found = re.subn(rf" {name}=\S*", f" {name}={value}", line)
        if found != 1:
            raise AssertionError(f"expected one field {name}, found {found}")
    return line


def slips(position):
    """The slip summary of a Play from 0 to `position` that was on 1 at the first count."""
    line = smoke_joined("slip_summary", startup_catchup_after_first=0, timeline_delta_at_first_present=1,
                        timeline_frames_after_first=max(0, position - 1))
    return with_fields(line, timeline_advance_by_path=f"drop_tick:{position}/whole_frame:0/loop_wrap:0/other:0")


def run(rows=9, pipeline="cpu", observations=None, unpaced=True, handed=None, failed=()):
    """A whole measured session, in the order finishPlaybackSmokeTelemetry() and the swap summary write it. Frame i is counted
    at 100 + 41 i ms on the Play clock and handed over then too, or on the texture route half a millisecond earlier, when its swap
    returned, so the last one is not in the microsecond of the stop. handed holds other hand-over times in microseconds. failed holds
    the rows whose render failed. The slider stands one past the frame that is counted, as the app advances it before it counts."""
    handed = handed or [(99_500 if pipeline == handoffs.PIPELINES[4] else 100_000) + 41_000 * i for i in range(rows)]
    tag = {p: 0 for p in handoffs.PIPELINES}
    tag[pipeline] = rows
    span = 41 * (rows - 1)
    fps = f"{1_000_000 * (rows - 1) / span / 1000:.3f}"
    whole = f"{1000 * rows / (13 + span):.3f}"
    drop = 0 if unpaced else 1
    out = [smoke("start", position=0, cut_in=1, cut_out=937, scale_request=1, start_serial=14, frame_telemetry=1,
                 drop_frame=drop, env_force_threads="unset", quality_mode=0),
           smoke("measured_session", id=1),
           smoke("summary", reason="play-stop", frame_telemetry=1, start_position=0, current_position=rows, presented_frames=rows, elapsed_ms=f"{13 + span}.000",
                 first_present_ms="13.000", timeline_delta=rows, timeline_delta_abs=rows, presented_fps=whole, timeline_fps=whole,
                 native_fps="23.976", pace_fps="23.976", start_serial=14,
                 total_frames=937, first_presented_frame=0, last_presented_frame=rows - 1, scale_request_start=1,
                 scale_request_last=1, scale_active_last=1, gui_fps_status_text="Playback: 23 fps", run_nonce=NONCE)]
    if unpaced:
        out.append(smoke("pace_unpaced", active=1, drop_frame=0, run_nonce=NONCE))
    out += [smoke("pace_summary", first_present_ms="13.000", paced_elapsed_ms=f"{span}.000", pace_fps="23.976",
                  timeline_fps_after_first_present=fps, presented_fps_after_first_present=fps, first_present_catchup_frames=1),
            smoke("gpu_summary", **{p + "_frames": n for p, n in tag.items()}),
            slips(rows)]
    columns = re.search(r'columns\(\)\s*\{\s*return "([^"]+)"', source("PlaybackFrameHandoff.h"))[1]
    out.append(smoke("handoffs", seen=rows, rows=rows, cols=columns, start_qpc_ms="87.000", stop_qpc_ms=f"{100 + span}.000", closed_qpc_ms=f"{100 + span}.000", closed_cut_in=1))
    texture = pipeline == handoffs.PIPELINES[4]
    observations = observations or [2] * rows
    data = [f"{14 + i},{i},{i},{i},1808,2268,{'1808,2268' if texture else '0,0'},1,{handoffs.PIPELINES.index(pipeline)},1,"
            f"{int(texture)},{0 if texture else observations[i]},{handed[i]},{int(texture)},{int(i in failed)}" for i in range(rows)]
    out += [smoke("handoff_batch", first=i, data=";".join(data[i:i + 8])) for i in range(0, rows, 8)]
    if unpaced:
        header = joined(re.search(r'\*header\(\)\s*\{\s*return ((?:"[^"]*"\s*)+);', source("PlaybackPresentTrace.h"))[1])
        out.append(smoke("present_trace_header", rows=rows, cols=header))
        out += [smoke("present_trace", row=f"{i},{i},{i + 1},{13 + 41 * i}.000" + ",0" * (header.count(",") - 3)) for i in range(rows)]
    if texture:
        out.append(smoke("swap_ring", seen=rows, rows=rows))
        # The app takes one time at the return of a swap and writes it in the row and here.
        swaps = [f"{i + 1},{handed[i] // 1000}.{handed[i] % 1000:03d},{14 + i},1,1" for i in range(rows)]
        out += [smoke("swap_batch", first=i, data=";".join(swaps[i:i + 8])) for i in range(0, rows, 8)]
        out.append(smoke("gpu_window_swaps", window_active=1, telemetry_enabled=1, swaps=rows, frames_presented=rows,
                         new_frame_swaps=rows, max_gap_ms="41.000", max_gap_before_serial=1, max_gap_after_serial=2,
                         head_gap_ms="13.000", tail_gap_ms="5.500", swap_fps=fps, new_frame_swap_fps=f"{rows * 1000 / (span + 5.5):.3f}",
                         new_frame_max_gap_ms="41.000", new_frame_p95_gap_ms="41.000", first_swap_utc="2026-12-25T01:02:03.004Z"))
    return out


def next_line(lines):
    """The line the app writes after the last one of these: finishPlaybackSmokeTelemetry() goes on after each of its records."""
    tag = re.search(r"playback_smoke\.(\w+)", lines[-1])
    return smoke({"summary": "summary_bad_frames", "gpu_window_swaps": "gpu_window_swap_calls"}.get(tag and tag[1], "cpu_summary"))


def audit(lines, **options):
    raw = ("\r\n".join([*lines, next_line(lines)]) + "\r\n").encode("utf-8")
    base = dict(sha256=hashlib.sha256(raw).hexdigest(), nonce=NONCE, width=1808, height=2268, pipeline="cpu",
                engine_mode=1, pace="unpaced", presenter="none")
    return handoffs.audit(raw, **{**base, **options})


def unexplained(result):
    """The rates of the presentation window that are null in this report without a reason, and a reason without such a null."""
    app = result["presentation_window"]
    wrong = []
    if (app["timeline_fps_after_first_present"] is None) != bool(app.get("unknown_timeline_travel")):
        wrong.append("timeline_fps_after_first_present")
    if (app["presented_fps_after_first_present"] is None) != bool(app.get("unknown_handoff_times") or result.get("unknown_render_status")):
        wrong.append("presented_fps_after_first_present")
    return wrong


class HandoffLinesOfTheCurrentSource(unittest.TestCase):
    CPU = dict(require_cpu_observations=True, expect_play=("0", "23.976", "0"))

    def test_an_unpaced_cpu_run_is_read_in_full(self):
        result = audit(run(), **self.CPU)
        self.assertEqual(result["issue_counts"], {})
        self.assertEqual(result["cpu_observations"], {"amaze": 9})
        self.assertTrue(result["timing_ids_checked"])

    def test_a_failed_render_is_an_issue_of_its_frame_and_no_delivery(self):
        texture = handoffs.PIPELINES[4]
        gpu = dict(pipeline=texture, presenter="cuda_amaze", pace="paced", require_swap_trace=True, require_stop_clock=True)
        for failed in ([0], [4], [8], [2, 6]):
            with self.subTest(failed=failed):
                result = audit(run(failed=failed), **self.CPU)
                self.assertEqual((result["issue_counts"], result["render_failed_frames"], result["rows"]),
                                 ({"render_failed": len(failed)}, failed, 9))
                result = audit(run(pipeline=texture, unpaced=False, failed=failed), **gpu)
                self.assertEqual((result["issue_counts"], result["render_failed_frames"]), ({"render_failed": len(failed)}, failed))
                self.assertEqual(result["window_swap_trace"]["between_frames_fps"], round((8 - len(failed)) * 1000 / 328, 3))

    def test_the_app_names_an_unreadable_frame_before_it_shows_it(self):
        # Review finding A2 of 41b5c67f. The row of such a frame says that its render did not fail, so the line that names it is what counts.
        # The app writes the line whatever its trace settings are, and before it takes the frame that it shows next.
        template = joined(re.search(r"inline QString badFrameLogFields\([^{]*\{\s*return " + LITERAL, source("BadFramePlaybackPolicy.h"))[1])
        line = PREFIX + "interaction_trace event=playback.bad_frame " + fill(template, dict(frame=4, reason="decode_failed", substitute=-1))
        lines = run()
        # The line names no clip. What the app writes about its clips around it does: that it closed one, with the trace on, or which one is open.
        freed = event("clip_lifecycle.free", reason="open_clip", generation=3)
        sample = event("look_assist.dynamic.sample_complete", open_generation=2)
        play = PREFIX + "interaction_trace event=play.triggered.end checked=1" + fill(REPLAY, dict(open_generation=2))
        for name, first, after in (("trace", [freed], []), ("names", [sample], [play, sample])):
            for at in (0, 1, 2):
                with self.subTest(clip=name, at=at):
                    told = [*lines[:at], line, *lines[at:]]
                    summary = next(i for i, text in enumerate(told) if "playback_smoke.summary " in text)
                    result = audit([*first, *told[:summary], *after, *told[summary:]], **self.CPU)
                    self.assertEqual((result["issue_counts"], result["first_issue_index"]), ({"known_unreadable": 1}, {"known_unreadable": 4}))
                    self.assertEqual(unexplained(result), [])
        # A Play after another clip, by the same lines, and a line that nothing ties to a clip.
        clean = audit(lines, **self.CPU)
        for name, before, after in (("trace", [freed, line, freed], []), ("names", [event("look_assist.dynamic.sample_complete", open_generation=1), line], [play]),
                                    ("nothing", [line], [])):
            with self.subTest(other=name):
                result = audit([*before, lines[0], *after, *lines[1:]], **self.CPU)
                self.assertEqual(result.pop("unplaced_unreadable_frames", [4]), [4])
                self.assertEqual(result, clean)
        result = audit([lines[0], line, *lines[1:]], **self.CPU)
        self.assertEqual((result["issue_counts"], result["render_failed_frames"], unexplained(result)), ({}, None, []))
        # The app writes the first of these at every change of the clip, and counts a clip where it has opened one.
        freeing = MAIN[MAIN.index("::freeActiveMlvObjectAfterLifecycleBarrier("):]
        self.assertIn('QStringLiteral("clip_lifecycle.free")', freeing[:freeing.index("\n}\n")])
        self.assertEqual(len(events("clip_lifecycle.free")), 1)
        self.assertEqual(len(re.findall(r"(?:\+\+\s*m_clipOpenGeneration|m_clipOpenGeneration\s*(?:\+\+|\+?=[^=]))", MAIN)), 1)
        written = MAIN[MAIN.index('logInteractionEvent( QStringLiteral( "playback.bad_frame" ),'):]
        self.assertTrue(written[:written.index(";")].endswith("mlvResolveDisplayFrame( m_pMlvObject, frame ) ) )"))
        ready = MAIN[MAIN.index("void MainWindow::drawFrameReady()"):]
        self.assertLess(ready.index("    refreshBadFrameIndicators( false );"), ready.index("RenderFrameThread::ReadyFrame readyFrame;"))

    def test_a_paced_gpu_run_joins_its_swaps(self):
        texture = handoffs.PIPELINES[4]
        result = audit(run(pipeline=texture, unpaced=False), pipeline=texture, presenter="cuda_amaze", pace="paced",
                       require_swap_trace=True, require_stop_clock=True, expect_play=("0", "23.976", "1"))
        self.assertEqual(result["issue_counts"], {})
        self.assertEqual(result["window_swap_trace"]["swaps"], 9)
        self.assertEqual(result["window_swap_trace"]["playback_window"]["max_gap_ms"], 41)
        # Both records date the first swap at its return, so both waits are the same.
        self.assertEqual(result["presentation_window"]["first_present_time"], "swap_return")
        self.assertEqual(result["presentation_window"]["play_to_first_present_ms"], 12.5)
        self.assertEqual(result["window_swap_trace"]["playback_window"]["play_to_first_swap_ms"], 12.5)

    def test_a_row_and_its_swap_that_name_two_returns_are_refused(self):
        # The input of review finding A1 of 9ab80b54: every swap is dated 1 ms before its row, with the stop between the last two times.
        texture = handoffs.PIPELINES[4]
        options = dict(pipeline=texture, presenter="cuda_amaze", pace="paced", require_swap_trace=True, require_stop_clock=True)
        def shifted(line):
            if "swap_batch" in line:
                return re.sub(r"(?<=[=;])(\d+),(\d+)\.", lambda m: f"{m[1]},{int(m[2]) - 1}.", line)
            return line.replace("stop_qpc_ms=428.000", "stop_qpc_ms=427.000").replace("tail_gap_ms=5.500", "tail_gap_ms=6.500").replace(
                "new_frame_swap_fps=" + f"{9000 / 333.5:.3f}", "new_frame_swap_fps=" + f"{9000 / 334.5:.3f}")
        with self.assertRaisesRegex(ValueError, "the row of request 14 says its swap returned at 99.500 ms, the swap record says 98.500"):
            audit([shifted(line) for line in run(pipeline=texture, unpaced=False)], **options)
        # The app writes the value of the row and that of the swap from one reading of the clock.
        self.assertEqual(WINDOW.count("noteRealSwapAt(m_lastPresentTailTiming.swap_return_stage_time);"), 2)
        self.assertIn("return swapReturnStageSeconds > 0.0 && handoffStageSeconds == swapReturnStageSeconds;", source("PlaybackFrameHandoff.h"))

    def test_no_other_smoke_line_disturbs_the_record(self):
        lines = run()
        known = {re.match(r"playback_smoke\.(\w+)", line[len(PREFIX):])[1] for line in lines}
        known |= {"swap_ring", "swap_batch", "gpu_window_swaps", *handoffs.SIDE}
        others = [PREFIX + fill(f, {"session": 1}) for f in SMOKE_FORMATS if re.match(r"playback_smoke\.(\w+)", f)[1] not in known]
        self.assertGreater(len(others), 20)
        mixed = [part for line in lines for part in (line, *others)]
        self.assertEqual(audit(mixed, **self.CPU), audit(lines, **self.CPU))

    def test_the_app_says_how_much_of_the_catch_up_came_after_the_first_frame(self):
        # Review finding A3 of 71df9e86. The app adds this part to first_present_catchup_frames and prints it in slip_summary.
        self.assertRegex(run()[6], r"playback_smoke\.slip_summary session=1 .* startup_catchup_after_first=0 ")
        self.assertEqual(MAIN.count("m_playbackSmokeFirstPresentTimelineDeltaAbs += slipSummary.startupCatchupAfterFirstFrames;"), 1)
        self.assertIn('<< QStringLiteral("startup_catchup_after_first=%1").arg( slip.startupCatchupAfterFirstFrames )', MAIN)

    def test_a_capped_record_is_refused(self):
        lines = run()
        self.assertIn("seen=9 rows=9", lines[7])
        lines[7] = lines[7].replace("seen=9 rows=9", "seen=5000 rows=4096")
        with self.assertRaisesRegex(ValueError, "missing or capped rows"):
            audit(lines, **self.CPU)

    def test_only_a_run_of_fresh_kernels_is_named_after_a_kernel(self):
        # MLV_CPU_*: 0 unobserved, 1 bilinear, 2 amaze, 3 cache, 4 ambiguous
        for observed, name in (([2] * 9, "amaze"), ([1] * 9, "bilinear"), ([3] + [2] * 8, "mixed"), ([2] * 8 + [0], "mixed"),
                               ([2] * 8 + [4], "mixed"), ([3] * 9, "cache"), ([0] * 9, "unobserved"), ([4] * 9, "ambiguous")):
            with self.subTest(observed=observed):
                self.assertEqual(audit(run(observations=observed), engine_mode=1)["cpu_run"], name)
        texture = handoffs.PIPELINES[4]
        self.assertIsNone(audit(run(pipeline=texture), pipeline=texture, presenter="cuda_amaze")["cpu_run"])

    def test_the_stop_reasons_are_the_ones_the_app_gives_a_measured_play(self):
        reasons = set(re.findall(r'finishPlaybackSmokeTelemetry\( "([^"]+)" \);', MAIN))
        self.assertEqual(reasons, {"play-stop", "visual-capture", "play-restart"})
        for reason in ("play-stop", "visual-capture"):
            lines = [line.replace("reason=play-stop", "reason=" + reason) for line in run()]
            self.assertEqual(audit(lines, **self.CPU), audit(run(), **self.CPU))

    STAMP = "m_playbackHandoffs.noteStop( mlv_stage_timing_now() * 1000.0 );"
    OFF = "ui->actionPlay->setChecked( false );"
    TOGGLE = "void MainWindow::on_actionPlay_toggled(bool checked)"
    # What a way to stop does before it switches Play off, up to OFF. The pause button switches it off at once.
    WAYS = {"pause": None, "stop button": "void MainWindow::on_actionStop_triggered()", "clip end": "//Stop on last frame of clip"}
    # The calls that can wait: the fence up to 5 ms, setPaused() for a lock, and the seek runs its slots.
    WAITS = ("m_sessionThumbnailLookAssistWorker.setPaused(", "invalidateSyncSession()", "ui->horizontalSliderPosition->setValue(")

    def toggle_code(self):
        body = MAIN[MAIN.index(self.TOGGLE):]
        return body[:body.index("\n}\n")]

    def recorded_stop(self, way, wait):
        """(the stop the app records, the moment Play is off), in microseconds. The order of the calls comes from the source;
        every call that can wait takes `wait`, and the first stamp of a session is kept."""
        before = MAIN[MAIN.index(self.WAYS[way]):] if self.WAYS[way] else self.OFF
        before = before[:before.index(self.OFF)]
        clock, stamp, off = 0, None, None
        for code in (before, self.toggle_code()):
            if code is not before:
                off = clock
            calls = sorted((m.start(), text) for text in ("m_playbackHandoffs.noteStop(", *self.WAITS) for m in re.finditer(re.escape(text), code))
            for _, text in calls:
                if text in self.WAITS:
                    clock += wait
                elif stamp is None:
                    stamp = clock
        return stamp, off

    def test_the_recorded_stop_is_the_moment_play_is_switched_off_whatever_waits(self):
        # Review finding A3. Each wait takes 0 to 6 ms (the fence allows 5), before the switch-off and after it.
        for way in self.WAYS:
            with self.subTest(way=way):
                stops = [self.recorded_stop(way, wait) for wait in range(0, 6_001, 250)]
                self.assertEqual([stamp - off for stamp, off in stops], [0] * 25)

    def test_there_is_one_stop_stamp_and_with_the_record_off_it_reads_no_clock(self):
        # Review finding A1. The arguments of a call are evaluated before the recorder can refuse it.
        self.assertEqual(re.findall(r"[^\n]*m_playbackHandoffs\.noteStop\([^\n]*", MAIN),
                         ["    if( !checked && m_playbackHandoffs.enabled() ) " + self.STAMP])
        toggle = self.toggle_code()
        for call in (*self.WAITS[:2], "invalidatePlaybackPrepForDisplayChange(", "drainPendingRetainedBayerReleases()",
                     "finishPlaybackSmokeTelemetry("):
            self.assertLess(toggle.index(self.STAMP), toggle.index(call), call)
        self.assertIn(".arg( m_playbackHandoffs.stopMs( now * 1000.0 ), 0, 'f', 3 ).arg( now * 1000.0, 0, 'f', 3 )\n", MAIN)

    def test_a_swap_painted_at_the_submission_is_dated_when_it_returned(self):
        # Review finding A6. Between the return of the swap and the record lies the app's own bookkeeping, which can wait.
        sites = [WINDOW[m.end():][:1600] for m in re.finditer(re.escape("glContext->swapBuffers(this);\n"), WINDOW)]
        self.assertEqual(len(sites), 2)
        for site in sites:
            record = re.search(r"noteRealSwap(?:At)?\([^\n]*\);", site)
            self.assertEqual(record[0], "noteRealSwapAt(m_lastPresentTailTiming.swap_return_stage_time);")
            self.assertRegex(site, r"^\s*m_lastPresentTailTiming\.swap_return_stage_time = mlv_stage_timing_now\(\);")
        body = WINDOW[WINDOW.index("void GpuDisplayWindow::noteRealSwapAt(double stageTime, bool atReturn)"):]
        body = body[:body.index("\n}\n")]
        self.assertIn("const double qpcMs = stageTime * 1000.0;", body)
        self.assertNotIn("mlv_stage_timing_now()", body)

    def test_the_record_says_of_each_swap_whether_its_time_is_the_return(self):
        # Review finding 4 of r14. Qt's own swap has no time at its return: the slot reads the clock and says so. Every other call
        # hands over a time read at the return, which is what the header's default says.
        self.assertIn("void noteRealSwapAt(double stageTime, bool atReturn = true);", source("GpuDisplayWindow.h"))
        self.assertEqual(re.findall(r"[^\n]*GpuDisplayWindow::noteRealSwap\);", WINDOW),
                         ["        connect(this, &QOpenGLWindow::frameSwapped, this, &GpuDisplayWindow::noteRealSwap);"])
        slot = WINDOW[WINDOW.index("void GpuDisplayWindow::noteRealSwap()"):]
        self.assertIn("    noteRealSwapAt( mlv_stage_timing_now(), false );\n}\n", slot[:slot.index("\n}\n") + 3])
        self.assertEqual(sorted(re.findall(r"noteRealSwap(?:At)?\([^\n]*\);", WINDOW)), sorted([
            "noteRealSwapAt( mlv_stage_timing_now(), false );", "noteRealSwapAt( mlv_stage_timing_now() );",
            *["noteRealSwapAt(m_lastPresentTailTiming.swap_return_stage_time);"] * 2, *["noteRealSwap();"] * 3]))
        self.assertEqual(self.code_from("glContext->swapBuffers(win);")[1:6], [
            "if ( swapTelemetryEnabled() )", "{", "if ( !playback_frame_handoff::requested() ) win->noteRealSwap();",
            "else if ( g_swapTelemetrySessionActive ) win->noteRealSwapAt( mlv_stage_timing_now() );", "}"])
        # Both log forms print the mark of the record itself.
        self.assertEqual(WINDOW.count("record.atReturn = atReturn;"), 1)
        self.assertEqual(WINDOW.count(".arg( record.atReturn ? 1 : 0 )"), 1)
        self.assertEqual(WINDOW.count(".arg( r.atReturn ? 1 : 0 );"), 1)
        self.assertIn('data << QStringLiteral( "%1,%2,%3,%4,%5" )', WINDOW)

    @staticmethod
    def code_from(text, at=0):
        """The lines of the window's source from this text on, without blank lines and comment lines."""
        lines = (line.strip() for line in WINDOW[WINDOW.index(text, at):].split("\n"))
        return [line for line in lines if line and not line.startswith("//")]

    def swap_clock(self, call, active, wait):
        """The clock reading noteRealSwap() records for a swap that returned at 0 and whose noteSwapCall() takes `wait`, with
        the record off, and how often a clock was read after the swap. The calls and their order come from the source."""
        slot = WINDOW[WINDOW.index("void GpuDisplayWindow::noteRealSwap()\n"):]
        slot = [line.strip() for line in slot[:slot.index("\n}\n")].split("\n")]
        clock, reads = 0, 0
        for line in call:
            if line.startswith("noteSwapCall("):
                clock += wait
            elif re.match(r"(?:if \( !playback_frame_handoff::requested\(\) \) win->|else )noteRealSwap\(\);", line):
                for step in slot:
                    if step == "if ( !g_swapTelemetrySessionActive ) return;" and not active:
                        return None, reads
                    if "mlv_stage_timing_now()" in step:
                        return clock, reads + 1
            elif "noteRealSwap" in line and "requested() ) noteRealSwapAt(" not in line and not line.startswith("else if"):
                # A call with no condition on the record is made with the record off too, with the argument it was given.
                return (0 if active else None), reads + line.count("mlv_stage_timing_now()")
        return None, reads

    def test_with_the_record_off_every_swap_is_dated_as_before_the_record(self):
        # sol's second finding on f16607dc. The merge base read the clock in noteRealSwap(), after noteSwapCall(), and for a closed
        # session not at all.
        routes = []
        for route in ("setPresentedAmazePostWbTexture(", "setPresentedGpuPlaybackReconAmazePostWbTexture("):
            at = WINDOW.index("bool GpuDisplayWindow::" + route)
            code = self.code_from("const double swapCallMs = elapsedMs() - swapCallStartMs;", at)
            routes.append((route, code[:code.index("paintedSynchronously = true;")], True))
        capture = self.code_from("glContext->swapBuffers(win);")
        routes.append(("capture", capture[1:capture.index("if ( swapTelemetryEnabled() ) win->m_tailWindow.grabSwap();")], False))
        for route, code, timed in routes:
            self.assertEqual(sum(line == "noteSwapCall(swapCallMs);" for line in code), timed)
            for wait in (0, 1, 2, 50):
                with self.subTest(route=route, wait=wait):
                    self.assertEqual(self.swap_clock(code, True, wait), (wait if timed else 0, 1))
                    self.assertEqual(self.swap_clock(code, False, wait), (None, 0))

    def test_without_the_record_the_swap_line_keeps_the_form_it_had(self):
        # Review finding A4 of 51d54655. The first text is the one of master, and only the switch of the record adds the mark.
        start = WINDOW.index('"gpu_window.swap session=%1')
        line = WINDOW[start:WINDOW.index(";\n", start)]
        self.assertEqual(joined(line[:line.index(" )\n")]), "gpu_window.swap session=%1 serial=%2 qpc_ms=%3 utc=%4 "
                         "presented_serial=%5 presented_serial_valid=%6")
        self.assertEqual([part.strip() for part in line.split("\n") if "atReturn" in part or "at_return" in part], [
            '+ ( playback_frame_handoff::requested() ? QStringLiteral( " at_return=%1" ).arg( record.atReturn ? 1 : 0 ) : QString() )'])

    def test_the_smoke_runner_starts_the_app_without_an_inherited_switch(self):
        runner = (QT.parents[1] / "tools" / "profiling" / "run-release-gui-smoke.ps1").read_text(encoding="utf-8")
        drop = '\n[void]$envBlock.Remove("MLVAPP_PLAYBACK_FRAME_HANDOFFS")'
        self.assertEqual(runner.count(drop), 1)
        self.assertLess(runner.index("$envBlock = $startInfo.EnvironmentVariables"), runner.index(drop))
        self.assertLess(runner.index(drop), runner.index("Add-EnvironmentPairs -Target $envBlock -Pairs $ExtraEnvironment"))

    def test_the_timing_trace_is_on_the_clock_of_the_summary(self):
        lines = run()
        first = next(i for i, line in enumerate(lines) if "present_trace session=1 row=0," in line)
        self.assertIn("row=0,0,1,13.000,", lines[first])
        for index, old, new in ((0, "13.000", "99999.000"), (0, "13.000", "13.002"), (0, "13.000", "nan"), (0, "13.000", "inf"),
                                (0, "13.000", "-1.000"), (3, "136.000", "95.000"), (3, "136.000", "94.000"), (8, "341.000", "341.002"),
                                (3, "136.000", "136")):
            bad = list(lines)
            self.assertIn(f",{old},", bad[first + index])
            bad[first + index] = bad[first + index].replace(f",{old},", f",{new},", 1)
            with self.subTest(row=index, time=new), self.assertRaises(ValueError):
                audit(bad, **self.CPU)
        renamed = [line.replace("i,frame,pos,t,iv", "i,frame,pos,wrong,iv") for line in lines]
        with self.assertRaisesRegex(ValueError, "unknown timing columns"):
            audit(renamed, **self.CPU)


class RecordsOfOnePlayAgree(unittest.TestCase):
    """PLAYBACK-FRAME-HANDOFF-LAND-1 r7: the fields of other records about a Play that are compared with the frame record."""

    def stopped(self, rows, stop, position=None, handed=None):
        """A run whose Play stop is at `stop` (ms on the clock of the record); the session starts at 87 and closes later. The slider goes
        from 0 to `position`, and the travel that the app writes goes with it."""
        closed = f"stop_qpc_ms={100 + 41 * (rows - 1)}.000 closed"
        lines = [line.replace(closed, f"stop_qpc_ms={stop} closed") for line in run(rows=rows, handed=handed)]
        if position is not None:
            span = 41 * (rows - 1)
            for old, new in ((f"current_position={rows} ", f"current_position={position} "), (f"timeline_delta={rows} ", f"timeline_delta={position} "),
                             (f"timeline_delta_abs={rows} ", f"timeline_delta_abs={position} "),
                             (f"timeline_fps={1000 * rows / (13 + span):.3f}", f"timeline_fps={1000 * position / (13 + span):.3f}"),
                             ("skipped_or_unpresented_frames=0", f"skipped_or_unpresented_frames={max(0, position - rows)}"),
                             ("timeline_fps_after_first_present=24.390", f"timeline_fps_after_first_present={1000 * max(0, position - 1) / span:.3f}")):
                self.assertEqual(sum(line.count(" " + old) for line in lines), 1, old)
                lines = [line.replace(" " + old, " " + new) for line in lines]
            lines = [slips(position) if "playback_smoke.slip_summary " in line else line for line in lines]
        return lines

    def test_only_what_was_handed_over_before_the_stop_counts_up_to_the_stop(self):
        # The oracle is exact: submission i was handed over 13 + 41 i ms into the session, Play stopped `us` into it.
        from fractions import Fraction
        import random
        rng = random.Random(1225)
        cases = [(2, 33_000), (9, 54_000), (9, 53_998), (9, 54_002), (9, 340_999)]
        for _ in range(300):
            rows = rng.randint(2, 20)
            cases.append((rows, rng.randint(15_000, 13_000 + 41_000 * (rows - 1) - 1)))
        for rows, us in cases:
            stop = 87_000 + us
            app = audit(self.stopped(rows, f"{stop // 1000}.{stop % 1000:03d}"), require_stop_clock=True)["presentation_window"]
            # A hand-over in the microsecond of the stop or the next one: the log does not say which came first.
            open_ = any(0 <= 13_000 + 41_000 * i - us <= 1 for i in range(rows))
            handed = sum(13_000 + 41_000 * i <= us for i in range(rows))
            span = us - 13_000
            with self.subTest(rows=rows, us=us):
                self.assertEqual(app["window_end"], "play_stop")
                self.assertEqual(app["presented_fps_after_first_present"],
                                 None if open_ else round(float(Fraction((handed - 1) * 10**6, span)), 3))
                # The travel is read at the close. With a frame handed over after the stop it is not the travel up to the stop.
                self.assertEqual(app["timeline_fps_after_first_present"],
                                 round(float(Fraction((rows - 1) * 10**6, span)), 3) if handed == rows and not open_ else None)
                self.assertEqual(app["submitted_after_play_stop"], None if open_ else rows - handed)

    def test_a_figure_the_log_cannot_date_is_not_reported(self):
        # The rows date a paced run too, without a timing trace. A log whose rows carry no hand-over time dates nothing, even
        # with a timing trace: its times are count times.
        lines = [line.replace("stop_qpc_ms=428.000 closed", "stop_qpc_ms=300.000 closed") for line in run(unpaced=False)]
        app = audit(lines, pace="paced", require_stop_clock=True)["presentation_window"]
        self.assertEqual([app[k] for k in self.DATED], [13, 200, "play_stop", 4, 20, None])
        for unpaced in (False, True):
            older = [re.sub(r",\d{6},[01],[01](?=;|$)", "", line).replace(",handoff_us,handoff_at_swap,render_failed", "") if "handoff" in line else line
                     for line in run(unpaced=unpaced)]
            app = audit(older, pace="unpaced" if unpaced else "paced", require_stop_clock=True)["presentation_window"]
            with self.subTest(unpaced=unpaced):
                self.assertEqual([app[k] for k in self.DATED], [None] * 6)
        # The toolbar Stop seeks back to cut-in before the summary reads the position, so the travel up to the stop is gone.
        handed = [100_000 + 41_000 * i for i in range(8)] + [427_000]
        for position, known in ((8, True), (9, True), (7, False), (0, False)):
            app = audit(self.stopped(9, "427.900", position, handed), require_stop_clock=True)["presentation_window"]
            with self.subTest(position=position):
                self.assertEqual(app["submitted_after_play_stop"], 0)
                self.assertEqual(app["timeline_fps_after_first_present"] is not None, known)

    DATED = ("play_to_first_present_ms", "first_present_to_stop_ms", "window_end", "submitted_after_play_stop",
             "presented_fps_after_first_present", "timeline_fps_after_first_present")

    def test_the_window_and_its_rate_run_on_hand_over_times(self):
        # Review finding A2, generated: each frame is counted up to 40 ms after its hand-over, and the last count can lie after
        # the stop although the hand-over does not (A1). The oracle is exact and knows only the hand-overs and the stop.
        from fractions import Fraction
        import random
        rng = random.Random(1185)
        for _ in range(300):
            rows = rng.randint(2, 20)
            handed = [100_000 + 41_000 * i - rng.randint(0, 40_000 if i else 12_000) for i in range(rows)]
            stop = rng.randint(handed[-1], 100_000 + 41_000 * (rows - 1) - 1) if rng.random() < .5 else handed[-1] + 1
            stop = min(max(stop, handed[-1]), 100_000 + 41_000 * (rows - 1))
            text = f"{stop // 1000}.{stop % 1000:03d}"
            with self.subTest(handed=handed, stop=stop):
                app = audit(self.stopped(rows, text, handed=handed), require_stop_clock=True)["presentation_window"]
                window = stop - handed[0]
                self.assertEqual(app["first_present_to_stop_ms"], window / 1000)
                self.assertEqual(app["play_to_first_present_ms"], (handed[0] - 87_000) / 1000)
                open_ = stop == handed[-1]      # the log does not say which came first
                self.assertEqual(app["submitted_after_play_stop"], None if open_ else 0)
                self.assertEqual(app["presented_fps_after_first_present"],
                                 None if open_ else round(float(Fraction((rows - 1) * 10**6, window)), 3))

    def test_impossible_hand_over_times_are_refused(self):
        good = [100_000, 141_000, 182_000]
        audit(run(rows=3, handed=good))
        for at, time in ((0, 86_998), (1, 99_999), (1, 141_002), (2, 140_999), (2, 182_002), (0, -1), (0, "")):
            bad = [time if i == at else t for i, t in enumerate(good)]
            with self.subTest(handed=bad), self.assertRaises(ValueError):
                audit(run(rows=3, handed=bad))

    def test_a_cut_in_that_moved_during_play_leaves_no_travel_rate(self):
        # Review finding A3: cut-in moves from 1 to 101 and the toolbar Stop seeks there before the next frame. Frames 0 to 8
        # were shown, the slider stands on 100, and the travel of 100 frames holds the seek.
        def log(closed_cut_in, position=100):
            return [line.replace("closed_cut_in=1", closed_cut_in) for line in self.stopped(9, "427.900", position, [100_000 + 41_000 * i for i in range(8)] + [427_000])]
        def travel(lines):
            app = audit(lines, require_stop_clock=True)["presentation_window"]
            return app["timeline_fps_after_first_present"], app.get("unknown_timeline_travel")
        moved = (None, "cut-in moved during Play")
        self.assertEqual(travel(log("closed_cut_in=101")), moved)
        self.assertEqual(travel(log("closed_cut_in=7", 9)), moved)        # moved, and the slider stands elsewhere
        self.assertEqual(travel([line.replace(" closed_cut_in=1", "") for line in log("closed_cut_in=1", 9)]),
                         (None, "the log does not say where cut-in stood at the close"))
        self.assertEqual(travel(log("closed_cut_in=1", 9)), (round(8_000_000 / 327_900, 3), None))
        # Review finding A2 of r12: moved and moved back. It stands where it stood, and only the app's flag tells.
        line = log("closed_cut_in=1", 9)
        self.assertEqual(travel([part.replace(" cut_in_moved=0", " cut_in_moved=1") for part in line]), moved)
        self.assertEqual(travel([part.replace(" cut_in_moved=0", "") for part in line]),
                         (None, "the log does not say whether cut-in moved during Play"))
        for flag in ("2", "", "00", "yes"):
            with self.subTest(flag=flag), self.assertRaisesRegex(ValueError, "invalid cut-in flag"):
                travel([part.replace(" cut_in_moved=0", " cut_in_moved=" + flag) for part in line])
        # The app prints the live box, which is where the toolbar Stop seeks to, and the flag that every move of the box sets.
        printed = MAIN[MAIN.index("closed_cut_in=%8 cut_in_moved=%9"):][:1100]
        self.assertRegex(printed, r"\.arg\( ui->spinBoxCutIn->value\(\) \)[^\n]*\n\s*\.arg\( m_playbackHandoffs\.cutInMoved\(\) \? 1 : 0 \);")
        handler = MAIN[MAIN.index("void MainWindow::on_spinBoxCutIn_valueChanged(int arg1)"):]
        handler = handler[:handler.index("\n}\n")]
        self.assertRegex(handler, r"const bool cutInMoved = m_cutInSeen\.moved\( ui->spinBoxCutIn->value\(\) \);\s*"
                                  r"if\( cutInMoved \) m_playbackHandoffs\.noteCutInMoved\(\);")

    def test_two_records_of_the_first_slider_position_that_disagree_give_no_travel_rate(self):
        # sol's second finding on 766dd371: the catch-up says one frame of travel, the first timing row says none. The one gives 24.398,
        # the other 27.447, and the log does not say which is right. slip_summary writes the same distance once more.
        lines = self.stopped(9, "427.900", 9, [100_000 + 41_000 * i for i in range(8)] + [427_000])
        for name, old, new, says in (("timing trace", "row=0,0,1,13.000", "row=0,0,0,13.000", "the timing trace says 0"),
                                     ("slip_summary", "timeline_delta_at_first_present=1 ", "timeline_delta_at_first_present=3 ",
                                      "timeline_delta_at_first_present says 3")):
            self.assertEqual(sum(line.count(old) for line in lines), 1)
            app = audit([line.replace(old, new) for line in lines], require_stop_clock=True)["presentation_window"]
            with self.subTest(name=name):
                self.assertIsNone(app["timeline_fps_after_first_present"])
                self.assertIn("the catch-up says 1, " + says, app["unknown_timeline_travel"])
        # All three are read from the slider in the call that counts the first frame.
        count = MAIN[MAIN.index("void MainWindow::notePlaybackSmokePresentedFrame("):]
        count = count[:count.index("\n}\n")]
        for text in ("qAbs( m_playbackSlipHistogram.timelineTravel( ui->horizontalSliderPosition->value() ) );",
                     "slipSample.timelinePosition = ui->horizontalSliderPosition->value();", "traceRow.position = slipSample.timelinePosition;"):
            self.assertEqual(count.count(text), 1, text)

    def test_the_app_moves_the_slider_forward_only_from_before_cut_in(self):
        # The hand-off reader rests on this: with cut-in on the first frame of the clip, two corrections cannot cancel each other.
        header = source("PlaybackFrameRange.h")
        tick = header[header.index("inline DropFrameTickResult advanceDropFrameTick(\n"):]
        tick = tick[:tick.index("\n}\n")]
        self.assertEqual(MAIN.count(".noteTimelineCorrection( "), 1)
        self.assertEqual(tick.count("result.corrected = true;"), 4)
        for text in ("const int loopWidth = cutOutValue - cutInValue + ( presentLastFrame ? 1 : 0 );", "if( currentPosition >= wrapAt )",
                     "else if( currentPosition < wrapAt - width )", "if( currentPosition < wrapAt || currentPosition >= wrapAt + 1.0 )",
                     "if( start > lastFrame )"):
            self.assertEqual(tick.count(text), 1, text)

    def test_no_field_can_be_missing_without_a_word(self):
        # Each field of each record is left out once. The log is refused in the reader's own words, or every rate that is null has its
        # reason. A Python error is neither.
        texture = handoffs.PIPELINES[4]
        handed = [100_000 + 41_000 * i for i in range(8)] + [427_000]
        gpu = dict(pipeline=texture, presenter="cuda_amaze", require_swap_trace=True, require_stop_clock=True)
        left_out = unknown = 0
        for lines, options in ((self.stopped(9, "427.900", 9, handed), dict(require_stop_clock=True)), (run(), {}), (run(pipeline=texture), gpu),
                               (run(pipeline=texture, unpaced=False), dict(gpu, pace="paced"))):
            self.assertEqual(unexplained(audit(lines, **options)), [])
            for at, line in enumerate(lines):
                for field in re.finditer(r' \w+=(?:"[^"]*"|\S*)', line):
                    left_out += 1
                    with self.subTest(record=line[len(PREFIX):][:40], field=field[0][:60]):
                        try:
                            result = audit([*lines[:at], line[:field.start()] + line[field.end():], *lines[at + 1:]], **options)
                        except ValueError:
                            continue
                        self.assertEqual(unexplained(result), [])
                        unknown += result["presentation_window"]["timeline_fps_after_first_present"] is None
        self.assertGreater(left_out, 1000)
        self.assertGreater(unknown, 4)

    def test_a_log_without_the_native_rate_is_refused_by_name(self):
        # Review finding A3 of a336070c: with the swap trace asked for, this was a KeyError.
        texture = handoffs.PIPELINES[4]
        gpu = dict(pipeline=texture, presenter="cuda_amaze", require_swap_trace=True, require_stop_clock=True)
        for lines, options in ((run(pipeline=texture), gpu), (run(), {})):
            with self.assertRaisesRegex(ValueError, "the log does not say the native rate"):
                audit([line.replace(" native_fps=23.976", "") if "playback_smoke.summary " in line else line for line in lines], **options)

    def test_the_frame_whose_own_finish_stops_play_gets_its_row(self):
        # Review finding A1. The tail tick of finishPresentedFrame() can stop Play, and the stop closes the session, so the
        # frame is held across the tick and the stop writes its row before the close.
        finish = MAIN[MAIN.index("void MainWindow::finishPresentedFrame("):]
        finish = finish[:finish.index("\n}\n")]
        steps = [finish.index(text) for text in (
            "if( m_playbackHandoffs.enabled() ) m_playbackHandoffUnrecorded.hold( displayFrame, readyFrame, requestContext );",
            "            timerFrameEvent();\n", "m_playbackHandoffUnrecorded.drop();",
            "notePlaybackSmokePresentedFrame( displayFrame, readyFrame, requestContext );")]
        self.assertEqual(steps, sorted(steps))
        self.assertEqual(finish.count("timerFrameEvent();"), 1)
        toggle = MAIN[MAIN.index("void MainWindow::on_actionPlay_toggled(bool checked)"):]
        toggle = toggle[:toggle.index("\n}\n")]
        write = toggle.index("m_playbackHandoffUnrecorded.writeTo(")
        self.assertLess(toggle.index(self.stop_stamp), write)
        self.assertRegex(toggle[write:], r"\{ notePlaybackSmokePresentedFrame\( frame, ready, context \); \} \);\s+finishPlaybackSmokeTelemetry\(")
        # The row takes the stamp of the hand-over itself. No clock is read for it.
        # The kind of that stamp comes from the frame's own swap, which every presentation clears first.
        self.assertRegex(MAIN, r"playback_frame_handoff::microseconds\( m_lastPlaybackPresentEndStageTime \),[^\n]*\n\s*playback_frame_handoff::"
                               r"isSwapReturn\( m_lastPlaybackPresentEndStageTime, m_lastPresentTailTiming\.swap_return_stage_time \),\n\s*"
                               r"readyFrame\.renderFailed[^\n]*\n\s*\} \);")
        present = MAIN[:MAIN.index("double presentHandOffStageTime = 0.0;")]
        self.assertIn("    m_lastPresentTailTiming = GpuPresentTailTiming();", present[present.rindex("\n}\n"):])

    stop_stamp = HandoffLinesOfTheCurrentSource.STAMP

    def test_the_travel_read_at_the_close_is_not_given_as_travel_up_to_the_stop(self):
        # The input of review finding A1: six frames are handed over after the stop, so the slider moved on after it too.
        app = audit(self.stopped(9, "200.000"), require_stop_clock=True)["presentation_window"]
        self.assertEqual(app["submitted_after_play_stop"], 6)
        self.assertIsNone(app["timeline_fps_after_first_present"])

    def test_after_the_seek_of_the_toolbar_stop_the_travel_is_unknown(self):
        # on_actionStop_triggered() puts the slider on cut-in, then switches Play off. The position can then be at or past the
        # last frame shown: two frames of source 0, or a Play that began before cut-in. Neither is travel of that Play.
        body = MAIN[MAIN.index("void MainWindow::on_actionStop_triggered()"):]
        self.assertLess(body.index("ui->horizontalSliderPosition->setValue( cutInFrame );"), body.index("ui->actionPlay->setChecked( false );"))
        for name, cut_in, shown in (("both frames are source 0", 1, 0), ("Play began before cut-in", 100, 1)):
            lines = []
            for line in self.stopped(2, "140.500", cut_in - 1, [100_000, 127_000]):
                line = (line.replace(" cut_in=1 ", f" cut_in={cut_in} ").replace("closed_cut_in=1", f"closed_cut_in={cut_in}")
                        .replace("last_presented_frame=1 ", f"last_presented_frame={shown} ")
                        .replace("15,1,1,1,", f"15,{shown},{shown},{shown},").replace("row=1,1,", f"row=1,{shown},"))
                lines.append(line)
            with self.subTest(name=name):
                app = audit(lines, require_stop_clock=True)["presentation_window"]
                self.assertEqual(app["submitted_after_play_stop"], 0)
                self.assertIsNone(app["timeline_fps_after_first_present"])

    def frame(self, **changes):
        values = dict(index=2, serial=15, display_frame=1, scale_request=1, scale_active=1, elapsed_ms="54.000")
        values.update(changes)
        # The slider stands one past the frame that is counted, as in run().
        return smoke("frame", **{"position": values["index"], **values})

    def identity(self, **changes):
        values = dict(session=1, native_fps="23.976", render_size_last="1808x2268")
        return PREFIX + "playback_smoke.run_identity " + " ".join(f"{k}={v}" for k, v in {**values, **changes}.items())

    def with_record(self, record, after="playback_smoke.start "):
        lines = run(rows=2)
        at = next(i for i, line in enumerate(lines) if after in line)
        return [*lines[:at + 1], record, *lines[at + 1:]]

    def test_every_record_of_a_frame_agrees_with_its_row(self):
        clean = audit(run(rows=2))
        self.assertEqual(audit(self.with_record(self.frame())), clean)
        # The app names the Play it timed after starting it; a frame record before that name does not make it another Play.
        first = self.frame(index=1, serial=14, display_frame=0)
        self.assertEqual(audit(self.with_record(first)), clean)
        for changes in (dict(scale_active=4), dict(scale_request=4), dict(serial=14), dict(display_frame=0),
                        dict(index=0), dict(index=3), dict(scale_active="")):
            with self.subTest(changes=changes), self.assertRaisesRegex(ValueError, "frame record"):
                audit(self.with_record(self.frame(**changes)))
        with self.assertRaisesRegex(ValueError, "frame record"):
            audit(self.with_record(self.frame()) + [self.frame()])

    def test_the_run_identity_agrees_with_the_summary_and_the_rows(self):
        header = source("LogLineField.h")
        for name in ("native_fps=", "render_size_last=", "playback_smoke.run_identity"):
            self.assertIn(name, header)
        clean = audit(run(rows=2))
        for record in (self.identity(), self.identity(render_size_last="na")):
            self.assertEqual(audit(self.with_record(record, "playback_smoke.gpu_summary ")), clean)
        for changes in (dict(native_fps="12.000"), dict(render_size_last="904x1134"), dict(native_fps="")):
            with self.subTest(changes=changes), self.assertRaisesRegex(ValueError, "run identity"):
                audit(self.with_record(self.identity(**changes), "playback_smoke.gpu_summary "))
        with self.assertRaisesRegex(ValueError, "run identity"):
            audit(self.with_record(self.identity()) + [self.identity()])

    def test_no_reconstruction_summary_counts_a_reduced_frame(self):
        clean = audit(run(rows=2))
        for tag in ("cpu_dualiso_recon_scale_summary", "gpu_dualiso_recon_scale_summary"):
            with self.subTest(tag=tag):
                self.assertEqual(audit(run(rows=2) + [smoke(tag, reduced_recon_frames=0)]), clean)
                with self.assertRaisesRegex(ValueError, "reduced reconstruction"):
                    audit(run(rows=2) + [smoke(tag, reduced_recon_frames=1)])
        # A reduced frame is one at a scale above 1, in both summaries. A change there must fail here first.
        self.assertIn("if( reconScale > 1", MAIN)
        self.assertIn("if( m_gpuReducedReconSessionLatched && m_gpuReducedReconSessionScale > 1 )", MAIN)


class EveryPlaceOfTheSliderIsReadOrHasItsReason(unittest.TestCase):
    """PLAYBACK-FRAME-HANDOFF-LAND-1 r34, the hub's ruling 2: every field of every record that states a place of the slider or a frame is
    read by the hand-off reader, or the reason why it says nothing about the travel stands here. A new field of the app fails here first."""

    SLIDER = re.compile(r"\.arg\( (?:ui->horizontalSliderPosition(?: \? ui->horizontalSliderPosition)?->value\(\)|m_newPosDropMode|dropModeBefore"
                        r"|static_cast<double>\( m_newPosDropMode \)|requestedFrame|activePlaybackTarget|positionBeforePlayback|baselineFrame|fallbackFrame"
                        r"|m_playbackSmokeStartPosition|currentPosition)[ ,]")
    # A frame that the app noted earlier, maybe before Play, when it put off an analysis of the look. It is no place of the line's own moment.
    EARLIER = {*((f"look_assist.apply.{why}", "frame") for why in ("skip_while_playing", "skip_manual_edit", "dedup_skip")),
               *((f"look_assist.{by}.frame_ready_apply", "baseline_frame") for by in ("setSliders", "toggle")),
               *((f"look_assist.{by}.frame_ready_wait_retry", "target_frame") for by in ("setSliders", "toggle")),
               ("look_assist.apply.defer_auto_warmup", "baseline_frame"), ("gui_smoke.look_assist_safety_fallback_settle", "frame")}
    # The cursor of drop frame mode. A Play that shows every frame can leave it where it was, and the same line names the slider in position.
    CURSOR = {(name, "drop_pos_before") for name in ("play.cut_range_repaired", "play.cut_range_repair_disabled")}
    PROFILE = "a profile run writes this to its own trace file, not to the log"
    # Variables of these names are printed elsewhere, but not in the log of a Play with a place of the slider.
    OTHER = {"position": "the argument of the handlers of the look's controls", "analysisFrame": "the frame that an analysis of the look read",
             "playActionSmokeInitialFrame": PROFILE, "playActionSmokeFinalFrame": PROFILE}
    # Lines that the app fills from the slider and that the reader takes from elsewhere, or not at all.
    AUDITED = {("playback_smoke.start", "position"), ("playback_smoke.summary", "start_position"), ("playback_smoke.summary", "current_position"),
               ("playback_smoke.frame", "position")}
    # The other fields of the smoke records of a Play, by name. READ: a test below or in test_playback_handoffs.py changes it.
    READ = "read"
    SHOWN = "the number of a frame that was shown, which its row holds"
    MODE = "a setting or a count, no place"
    CUT = "where the cut stood, not the slider"
    LENGTH = "a distance without a place, and made of counts that only go forward"
    FIELDS = {
        "position": READ, "start_position": READ, "current_position": READ, "source_start_frame": READ, "timeline_delta": READ,
        "timeline_delta_abs": READ, "timeline_delta_at_first_present": READ, "timeline_frames_after_first": READ,
        "timeline_advance_by_path": READ, "first_present_catchup_frames": READ, "startup_catchup_after_first": READ,
        "first_presented_frame": READ, "last_presented_frame": READ, "cut_in": READ, "cut_out": READ, "closed_cut_in": READ, "cut_in_moved": READ,
        "timeline_fps": READ, "timeline_fps_after_first_present": READ,
        "display_frame": SHOWN, "first_frame": SHOWN, "last_frame": SHOWN, "frame": SHOWN, "max_interval_frame": SHOWN,
        "max_present_interval_frame": SHOWN, "max_gui_busy_frame": SHOWN, "present_setup_max_frame": SHOWN, "present_setup_max_steady_frame": SHOWN,
        "source_frame": SHOWN, "prev_probe_frame": SHOWN, "start_frame": "the frame on the screen before Play",
        "sync_frame": READ, "seek_frame": READ,
        "engine_target": "source_start_frame and source_advanced once more: the furthest place, never the lowest",
        "source_advanced": LENGTH, "timeline_advanced": LENGTH, "max_jump": LENGTH, "startup_catchup_frames": LENGTH,
        "pending_advance": MODE, "drop_frame": MODE, "advance_early": MODE, "advance_request": MODE, "jump_to_first_count": MODE,
        "timeline_after_first": "a rate made of timeline_frames_after_first", "timeline_after_first_raw": "a rate made of the two distances that are read",
    }
    NAMES = re.compile(r"position|timeline_|cut_in|cut_out|_frame$|^frame$|seek|engine_target|_advance|advance_|catchup|jump")
    NO_PLACE = re.compile(r"_(?:ms|fps|env|sha256|count|frames_env)$")

    def sites(self):
        """(record, field, format string, number of its %N) of every logged field that the app fills from the slider."""
        formats = [(m.start(), m.end(), joined(m[1])) for m in re.finditer(LITERAL, MAIN)]
        for site in self.SLIDER.finditer(MAIN):
            start, end, text = [f for f in formats if f[1] <= site.start() and "%" in f[2]][-1]
            between = MAIN[end:site.start()]
            number = between.count(".arg(") + 1 + between.count("QString::fromLatin1( site ), reason, QString::fromLatin1(") * 2
            name = re.match(r"((?:playback_smoke|gui_smoke)\.\w+)", text)
            name = name[1] if name else [f[2] for f in formats if f[1] <= start and re.fullmatch(r"[a-z]\w*(?:\.\w+)+", f[2])][-1]
            yield name, re.search(rf'(\w+)="?%{number}(?!\d)', text)[1], text, number

    def test_each_line_with_the_slider_that_shows_a_place_before_the_start_leaves_no_figure(self):
        play = (10, [10, 12], [12, 13], 13, [100, 139], 159)
        options = dict(pipeline="cpu", presenter="none")
        clean = inspect(replay(*play), **options)
        self.assertEqual(clean["presentation_window"]["timeline_fps_after_first_present"], 16.949)
        sites, profile, checked = list(self.sites()), 0, set()
        self.assertEqual((self.AUDITED | self.EARLIER | self.CURSOR) - {site[:2] for site in sites}, set())
        self.assertEqual({name for name, field in self.CURSOR} - {name for name, field, *_ in sites if field == "position"}, set())
        for name, field, text, number in sites:
            if text.startswith("render-"):
                profile += 1
                continue
            if (name, field) in self.AUDITED:
                continue
            for place in ("8", "8.900") if field in ("timeline", "drop_pos_before") else ("8",):
                def line(value):
                    filled = re.sub(r"%\d+", "11", re.sub(rf"%{number}(?!\d)", value, text))
                    return filled if text.startswith(name) else f"interaction_trace event={name} {filled}"
                with self.subTest(name=name, field=field, place=place):
                    self.assertEqual(inspect(replay(*play, during=[line("11")]), **options), clean)
                    result = inspect(replay(*play, during=[line(place)]), **options)
                    app = result["presentation_window"]
                    if (name, field) in self.EARLIER | self.CURSOR:
                        self.assertEqual(result, clean)
                        continue
                    self.assertIsNone(app["timeline_fps_after_first_present"])
                    self.assertEqual(app["unknown_timeline_travel"].partition(": ")[2],
                                     f"{field} of {name} says 8, Play started on 10")
            checked.add((name, field))
        self.assertEqual(profile, 3, self.PROFILE)
        self.assertGreater(len(checked), 35)

    def test_no_variable_that_holds_the_slider_is_logged_unseen(self):
        # sites() finds a variable by its name. Another one that the app fills from the slider and logs fails here.
        held = set(re.findall(r"(\w+) = (?:ui->horizontalSliderPosition->value\(\)|m_newPosDropMode);", MAIN))
        logged = {name for name in held if re.search(rf"\.arg\( {name}[ ,]", MAIN)}
        self.assertEqual({name for name in logged if not self.SLIDER.search(f".arg( {name} )")}, set(self.OTHER))
        self.assertGreater(len(logged - set(self.OTHER)), 5)

    def test_the_place_of_a_legacy_audio_sync_counts(self):
        # Such a sync starts the sound where the engine stands. The app writes that after the close. The other modes name frames that were shown.
        self.assertIn("m_pAudioPlayback->noteLegacyStart( syncFrame, static_cast<int>( displayFrame ) );", MAIN)
        text = replay(10, [10, 12], [12, 13], 13, [100, 139], 159)
        for mode, sync, seek, why in (("legacy", 10, 12, None), ("legacy", 10, 8, "seek_frame"), ("legacy", 8, 12, "sync_frame"),
                                      ("prepared", 10, 8, None), ("none", -1, -1, None)):
            line = smoke("audio_start", mode=mode, sync_frame=sync, seek_frame=seek)
            app = inspect(text + line + "\r\n", pipeline="cpu", presenter="none")["presentation_window"]
            with self.subTest(mode=mode, sync=sync, seek=seek):
                self.assertEqual((app["timeline_fps_after_first_present"], app.get("unknown_timeline_travel")), (16.949, None) if why is None else (
                    None, "the slider or a display number was before the start position of Play: "
                          f"{why} of playback_smoke.audio_start says 8, Play started on 10"))

    def test_every_field_of_the_smoke_records_that_names_a_place_or_a_way_has_its_answer(self):
        found = set()
        for text in {*SMOKE_FORMATS, *(joined(m[1]) for m in re.finditer(r"<< " + LITERAL, MAIN[MAIN.index("playback_smoke.slip_summary session=%1"):][:9000]))}:
            found |= {name for name in re.findall(r"(?:^| )(\w+)=(?:%\d|drop_tick:)", text) if self.NAMES.search(name) and not self.NO_PLACE.search(name)}
        self.assertEqual(found - set(self.FIELDS), set(), "a field of the app without an answer")
        self.assertEqual({name for name, answer in self.FIELDS.items() if not answer}, set())
        self.assertGreater(len(found), 30)


class PreparationLinesOfTheCurrentSource(unittest.TestCase):
    BOUND = ("inputs_sha256", "raw_fixes_enabled", "binding_sha256", "open_generation", "play_scale")

    def lines(self):
        keys = "0:120:6100:4;936:140:6200:5"
        cut = dict(position=0, cut_in=1, cut_out=937, checked=1, action_checked=1, file_loaded=1)
        sampler = joined(re.search(r"QString recordFields\(\) const\s*\{\s*return " + LITERAL, source("DynamicLookAssistSampler.h"))[1])
        gate = "play_gate.reserved"
        return [
            event("look_assist.dynamic.sample_start", cut_in=0, cut_out=936, anchor=468, exp=120, temp=6100, tint=4),
            PREFIX + "interaction_trace event=look_assist.dynamic.sampler "
            + fill(sampler, dict(mode="child", fallback="none", elapsed_ms=8750, curve_sha256="2" * 64)),
            event("look_assist.dynamic.sample_complete", keyframes=2, dynamic=1, curve_source="measured", measured_keyframes=2,
                  measured_dynamic=1, keys=keys, measured_keys=keys),
            event("automation.look_assist_precheck", site="gui-smoke", eligible=1, wait_ms=9010, reason="candidate"),
            event("gui_smoke.look_assist_settle", enabled=1, diagnostics_valid=1, wait_ms=9010, scene="shade"),
            event("automation.look_assist_precheck", site="gui-smoke-measured", eligible=1, wait_ms=10322, reason="candidate"),
            event(gate, site="gui-smoke-measured", pace_mode="native", **cut),
            event("play.toggled.begin", **cut),
            smoke("start", scale_request=1, **cut),
            event("play.toggled.end", **cut),
            event("play.triggered.begin", **cut),
            event("play.triggered.end", which=-1, **cut) + fill(REPLAY, {}),
            smoke("measured_session", id=1),
            smoke("summary", reason="play-stop", start_position=0, presented_frames=9, gui_fps_status_text="Playback: 23 fps",
                  run_nonce=NONCE),
        ]

    def verify(self, lines, nonce=NONCE, **options):
        raw = ("\r\n".join([*lines, next_line(lines)]) + "\r\n").encode("utf-8")
        return preparation.verify(raw, hashlib.sha256(raw).hexdigest(), nonce=nonce, **options)

    def test_the_order_and_cut_checks_read_the_current_lines(self):
        self.assertEqual(self.verify(self.lines()), dict(keyframes=2, preparation_ms=9010, final_precheck_ms=10322, position=0))

    def test_the_summary_is_written_after_the_stop_line_and_before_the_stop_ends(self):
        # The preparation reader takes the summary as the end of Play. In the app one unbroken call leads from the stop to it.
        toggle = MAIN[MAIN.index("void MainWindow::on_actionPlay_toggled(bool checked)"):]
        toggle = toggle[:toggle.index("\n}\n")]
        steps = [toggle.index(text) for text in ('"play.toggled.begin"', 'finishPlaybackSmokeTelemetry( "play-stop" );',
                                                 "resumePendingLookAssistAfterPlayStop();", '"play.toggled.end"')]
        self.assertEqual(steps, sorted(steps))

    def test_an_older_saved_edit_is_no_fresh_sampling_in_any_mode(self):
        lines = self.lines()
        done = next(i for i, line in enumerate(lines) if "sample_complete" in line)
        self.assertIn("curve_source=measured", lines[done])
        def delivered(source, exposure):
            text = lines[done].replace("curve_source=measured", "curve_source=" + source).replace(" keys=0:120:", f" keys=0:{exposure}:")
            return self.verify([*lines[:done], text, *lines[done + 1:]])
        self.assertEqual(delivered("live_trim", 125), self.verify(lines))
        for source, exposure in (("saved_edit", 125), ("saved_edit", 120), ("measured", 125), ("live_trim", 120), ("other", 125), ("", 125)):
            with self.subTest(source=source, exposure=exposure), self.assertRaisesRegex(ValueError, "not freshly sampled"):
                delivered(source, exposure)

    def test_the_limits_of_a_keyframe_are_the_ones_the_app_parses_with(self):
        header = (QT.parents[1] / "src" / "batch" / "LookAssistAnalysis.h").read_text(encoding="utf-8")
        limit = {name: int(value) for name, value in re.findall(r"static const int kLookAssist(\w+) = (-?\d+);", header)}
        self.assertEqual(preparation.KEY_LIMITS, tuple((limit[k + "Min"], limit[k + "Max"]) for k in ("Exposure", "Temperature", "Tint")))

    def test_an_automatic_start_that_runs_before_the_keyframes_is_refused(self):
        lines = self.lines()
        with self.assertRaisesRegex(ValueError, "before keyframe"):
            self.verify([lines[0], lines[8], *lines[1:8], *lines[9:]])

    def test_a_log_without_the_grade_binding_never_earns_a_measured_grade(self):
        # A build from before PR 1089 prints no binding and proves order and cut only. Its fields are removed here.
        unbound = [re.sub(rf" (?:{'|'.join(self.BOUND)})=\S*", "", line) for line in self.lines()]
        self.assertEqual(self.verify(unbound)["keyframes"], 2)
        for options in (dict(require_measured=True), dict(require_play_scale=True)):
            with self.subTest(options=options), self.assertRaises(ValueError):
                self.verify(unbound, **options)


def writer(text, at):
    """The level of the statement that holds this place: the last log call begun before it."""
    return re.findall(r"\bq(Debug|Info|Warning|Critical)\(\)", text[:at])[-1]


class TheReadersTakeTheLinesAsTheAppFramesThem(unittest.TestCase):
    """PLAYBACK-FRAME-HANDOFF-LAND-1 r16, review findings A2 and A3 of 51d54655, and the sweep of every other record of the two readers."""

    STRICT = (dict(require_measured=True), dict(require_play_scale=True))
    BREAKS = LOG_FIELD[LOG_FIELD.index("inline bool breaksField( uint u )"):LOG_FIELD.index("// A value written as one field")]

    def bound(self):
        """The preparation lines with a grade binding that holds. PR 1089 brought its fields into the app's own formats."""
        digest = hashlib.sha256(b"0:120:6100:4;936:140:6200:5").hexdigest()
        bind = dict(open_generation=7, binding_sha256="3" * 64)
        values = {"sample_start ": dict(raw_fixes_enabled=1, inputs_sha256="1" * 64), "dynamic.sampler ": dict(curve_sha256=digest),
                  "sample_complete ": dict(measured=1, curve_sha256=digest, inputs_sha256="1" * 64, **bind),
                  "play.triggered.end ": dict(play_raw=1, play_iso=1, play_interp=1, play_fullres=1, play_scale=1, **bind)}
        lines = []
        for line in PreparationLinesOfTheCurrentSource().lines():
            for name, fields in values.items():
                if name in line:
                    line = with_fields(line, **fields)
            lines.append(line)
        return lines

    # The fields of PR 1089: those the reader needs, and those it can do without.
    GRADE_FIELDS = {
        "sample_start ": ("raw_fixes_enabled inputs_sha256", "dual_iso_mode dual_iso_interp dual_iso_alias_map dual_iso_fullres"),
        "sample_complete ": ("curve_sha256 measured binding_sha256 open_generation", "inputs_sha256 raw_black raw_white chroma_smooth"),
        "play.triggered.end ": ("binding_sha256 open_generation play_raw play_iso play_interp play_alias play_fullres play_force_mean "
                                "play_disable_alias play_scale", "play_raw_black play_raw_white play_chroma")}

    def test_every_field_of_the_grade_binding_is_printed_once_and_the_needed_ones_are_needed(self):
        lines, strict = self.bound(), dict(require_play_scale=True)
        expected = self.prepared(lines, **strict)
        self.assertEqual(expected["runtime"], dict(raw=1, iso=1, interp=1, alias=0, fullres=1, force_mean=0, disable_alias=0, scale=1))
        self.assertEqual((expected["inputs_sha256"], expected["binding_sha256"]), ("1" * 64, "3" * 64))
        # The line of the request and the one of the delivery print one digest of the inputs.
        self.assertEqual((MAIN.count("const QString inputsDigest = "), MAIN.count(".arg( inputsDigest )")), (1, 2))
        # Both lines that end a trigger carry the replay fields, with audio and without.
        self.assertEqual(MAIN.count(" + replayEvidence() );"), len(events("play.triggered.end")))
        for record, (needed, unread) in self.GRADE_FIELDS.items():
            at = next(i for i, line in enumerate(lines) if record in line)
            for name in (needed + " " + unread).split():
                with self.subTest(record=record, name=name):
                    self.assertEqual(lines[at].count(f" {name}="), 1)
                    without = [*lines[:at], re.sub(rf" {name}=\S*", "", lines[at]), *lines[at + 1:]]
                    if name in needed.split():
                        with self.assertRaises(ValueError):
                            self.prepared(without, **strict)
                    else:
                        self.assertEqual(self.prepared(without, **strict), expected)
                    # The reader keeps refusing a doubled key, whichever value comes second.
                    doubled = [*lines[:at], lines[at] + f" {name}=1", *lines[at + 1:]]
                    with self.assertRaisesRegex(ValueError, "invalid or duplicate field"):
                        self.prepared(doubled, **strict)

    def prepared(self, lines, **options):
        return PreparationLinesOfTheCurrentSource().verify(lines, **options)

    def test_a_refused_exposure_step_is_read_in_the_frame_the_app_gives_it(self):
        found = [(m.start(), joined(m[1])) for m in re.finditer(LITERAL, MAIN) if joined(m[1]).startswith(preparation.EXPOSURE_STEP + " ")]
        steps = [(writer(MAIN, at), fill(text, dict(applied=1))) for at, text in found]
        self.assertEqual([(level, re.search(r"applied=\S+(?: reason=\S+)?", text)[0]) for level, text in steps], [
            ("Warning", "applied=0 reason=invalid_at_ms"), ("Warning", "applied=0 reason=invalid_delta"), ("Info", "applied=1")])
        lines = self.bound()
        at = next(i for i, line in enumerate(lines) if "measured_session" in line) + 1
        for options in self.STRICT:
            expected = self.prepared(lines, **options)
            for level, text in steps:
                line = PREFIX.replace("INFO", level.upper()) + text
                with self.subTest(line=text, options=options):
                    if level == "Warning":
                        self.assertEqual(self.prepared([*lines[:at], line, *lines[at:]], **options), expected)
                    else:
                        with self.assertRaisesRegex(ValueError, "grade changed during Play"):
                            self.prepared([*lines[:at], line, *lines[at:]], **options)

    def test_every_other_record_of_the_readers_is_information(self):
        levels = {}
        for text in (MAIN, WINDOW):
            for found in re.finditer(LITERAL, text):
                name = re.match(r"playback_smoke\.(\w+) |(gpu_window\.swap) ", joined(found[1]))
                if name:
                    levels.setdefault(name[1] or name[2], set()).add(writer(text, found.start()))
        # Three records are put together first and written later.
        for name, text, statement in (("slip_summary", MAIN, "qInfo().noquote() << fields.join( QLatin1Char(' ') );"),
                                      ("run_identity", MAIN, "qInfo().noquote() << log_line_field::runIdentityLine( identity );"),
                                      ("swap_ring", WINDOW, "for ( const auto &line : lines ) qInfo().noquote() << line;")):
            self.assertEqual(text.count(statement), 1, name)
            levels[name] = {"Info"}
        levels["swap_batch"] = levels["swap_ring"]
        for name in (*handoffs.TAGS, "swap_ring", "swap_batch", "gpu_window_swaps", "gpu_window.swap"):
            with self.subTest(name=name):
                self.assertEqual(levels[name], {"Info"})
        # Every event goes through one function.
        event_writer = MAIN[MAIN.index("static void logInteractionEvent("):]
        self.assertTrue(event_writer[:event_writer.index("\n}\n")].endswith("\n    qInfo().noquote() << message;"))
        self.assertEqual(MAIN.count('"interaction_trace event='), 1)

    def written(self, raw):
        """An environment value as the app writes it. The single characters it maps are read from LogLineField.h; the classes it
        names there are controls, spaces, separators, format characters and lone surrogates."""
        import unicodedata
        mapped = {m[1] for m in re.finditer(r"u == '(.)'", self.BREAKS)}
        return "".join("_" if c in mapped or c.isspace() or unicodedata.category(c) in ("Cc", "Cf", "Cs", "Zs", "Zl", "Zp") else c
                       for c in raw) or "unset"

    def test_a_value_of_the_environment_is_one_field_for_both_readers(self):
        # '8"' is the input of the review. Each value of the start line goes where the app prints an environment value.
        clean, prepared = audit(run()), self.prepared(self.bound(), require_measured=True)
        values = ['8"', '"', '"8"', '""', 'a"b"c', "8'", "a b", "a\tb", "a=b", "=", "x scale_request=4", '" scale_request=4 x="',
                  "x\r\nscale_request=4", "x\x00y", "x\x1ay", "x\x7fy", "x\x85y", "x\xa0y", "x\u2028y", "x\ufeffy", "", " ", "%5", "(a.cpp:3)",
                  "x (a.cpp:3)"]
        names = re.findall(r"env_\w+(?==)", next(f for f in SMOKE_FORMATS if f.startswith("playback_smoke.start ")))
        self.assertGreater(len(names), 15)
        for raw in values:
            value = self.written(raw)
            for name in names:
                def line_with(lines, text):
                    return [re.sub(rf" {name}=\S*", lambda _: f" {name}={text}", line) if "playback_smoke.start " in line else line
                            for line in lines]
                with self.subTest(raw=raw, name=name):
                    line = next(line for line in line_with(run(), value) if "playback_smoke.start " in line)
                    fields, _ = handoffs.record_fields(line, line.index(" session="))
                    self.assertEqual((fields[name], fields["scale_request"]), (value, "1"))
                    self.assertEqual(audit(line_with(run(), value)), clean)
                    self.assertEqual(self.prepared(line_with(self.bound(), value), require_measured=True), prepared)
        # An older build wrote the quote as it was. Both readers refuse that line, as before.
        for lines, read in ((run(), audit), (self.bound(), self.prepared)):
            old = [re.sub(r" env_force_threads=\S*", ' env_force_threads=8"', line) for line in lines]
            self.assertNotEqual(old, lines)
            with self.assertRaisesRegex(ValueError, "invalid or duplicate field"):
                read(old)


class ARecordCountsOnlyWhenItIsWhole(unittest.TestCase):
    """PLAYBACK-FRAME-HANDOFF-LAND-1 r18, sol's finding on da90ee99: a log cut inside the summary still gave figures."""

    MODES = (dict(), dict(require_measured=True), dict(require_play_scale=True))

    def cuts(self, lines, at):
        """The log up to line `at`, cut after every byte of that line and of its line end, bare and with each line end added, once
        and twice. Yields the bytes, and whether that line counts: all of it is there, with a line end and a byte of the next line."""
        head = "".join(line + "\r\n" for line in lines[:at]).encode()
        line = lines[at].encode()
        for size in range(1, len(line) + 1):
            for end in (b"", b"\r", b"\n", b"\r\n", b"\n\n", b"\r\n\r\n"):
                yield head + line[:size] + end, False
        for end in (b"\n", b"\r\n"):
            yield head + line + end + b"[", True

    def sweep(self, lines, at, read, expected):
        """No cut gives a figure. With `expected`, the whole line gives it."""
        for raw, whole in self.cuts(lines, at):
            with self.subTest(size=len(raw), end=raw[-2:]):
                if whole and expected is not None:
                    self.assertEqual(read(raw), expected)
                else:
                    with self.assertRaises(ValueError):
                        read(raw)

    def test_a_summary_cut_after_any_byte_gives_no_figure(self):
        lines = TheReadersTakeTheLinesAsTheAppFramesThem().bound()
        at = len(lines) - 1
        self.assertRegex(lines[at], r"playback_smoke\.summary session=1 .* run_nonce=" + NONCE + "$")
        for options in self.MODES:
            def read(raw, options=options):
                return preparation.verify(raw, hashlib.sha256(raw).hexdigest(), nonce=NONCE, **options)
            with self.subTest(options=options):
                self.sweep(lines, at, read, PreparationLinesOfTheCurrentSource().verify(lines, **options))

    def test_only_a_nonce_in_full_ends_the_summary(self):
        # The forms: a GUID (run-release-gui-smoke.ps1), "n" and a GUID (New-GuiSmokeRunNonce), and the app's "none".
        lines = TheReadersTakeTheLinesAsTheAppFramesThem().bound()
        def ending(nonce):
            return [*lines[:-1], lines[-1].replace("run_nonce=" + NONCE, "run_nonce=" + nonce)]
        for options in self.MODES:
            expected = PreparationLinesOfTheCurrentSource().verify(lines, **options)
            for nonce in (NONCE.upper(), "n" + NONCE, "none"):
                with self.subTest(nonce=nonce, options=options):
                    self.assertEqual(PreparationLinesOfTheCurrentSource().verify(ending(nonce), nonce, **options), expected)
            for nonce in ("", "0", "n", "non", NONCE[:8], NONCE[:31], NONCE + "0", "n" + NONCE[:31], "g" + NONCE[1:], NONCE.upper(),
                          NONCE + " unrelated=1"):      # the last one: the nonce itself, and a field after it
                with self.subTest(nonce=nonce, options=options), self.assertRaisesRegex(ValueError, "went on and ended"):
                    PreparationLinesOfTheCurrentSource().verify(ending(nonce), **options)

    def test_a_nonce_in_another_letter_case_is_another_run(self):
        # sol's first finding on f16607dc. The app keeps the letter case of MLVAPP_RUN_NONCE.
        import random
        import string
        lines = TheReadersTakeTheLinesAsTheAppFramesThem().bound()
        def read(end, written, asked, options):
            raw = (end.join([*lines, next_line(lines)]) + end).replace("run_nonce=" + NONCE, "run_nonce=" + written).encode()
            return preparation.verify(raw, hashlib.sha256(raw).hexdigest(), nonce=asked, **options)
        cases = [("PrepRun123", "PrepRun123"), ("PrepRun123", "preprun123"), ("preprun123", "PrepRun123"), ("PREPRUN123", "PrepRun123")]
        # The oracle: the log counts for the very nonce asked for, and for no other.
        rng = random.Random(1185)
        for _ in range(100):
            written = "".join(rng.choices(string.ascii_letters + string.digits, k=rng.randint(8, 64)))
            cases += [(written, written), (written, "".join(rng.choice((c, c.swapcase())) for c in written))]
        for options in self.MODES:
            expected = PreparationLinesOfTheCurrentSource().verify(lines, **options)
            for end in ("\n", "\r\n"):
                for written, asked in cases:
                    with self.subTest(written=written, asked=asked, end=end, options=options):
                        if written == asked:
                            self.assertEqual(read(end, written, asked, options), expected)
                        else:
                            with self.assertRaisesRegex(ValueError, f"wrong run.*run_nonce of playback_smoke.summary is '{written}', "
                                                                    f"expected '{asked}'"):
                                read(end, written, asked, options)
        self.assertGreater(sum(a != b and a.lower() == b.lower() for a, b in cases), 90)
        # What the app keeps is the value itself.
        rule = source("PlaybackFrameRange.h")
        keep = rule[rule.index("sanitizeRunNonce("):]
        self.assertNotRegex(keep[:keep.index("\n}\n")], r"toLower|toUpper|toCaseFolded|tolower|toupper")

    def test_a_nonce_cut_to_another_one_is_another_run(self):
        # sol's second finding on 3b10003d: 33 digits cut to 32. Fable's further input: none1234 cut to none.
        lines = TheReadersTakeTheLinesAsTheAppFramesThem().bound()
        head = "\r\n".join(lines).replace("run_nonce=" + NONCE, "run_nonce=").encode()
        for options in self.MODES:
            expected = PreparationLinesOfTheCurrentSource().verify(lines, **options)
            def read(raw, nonce, options=options):
                return preparation.verify(raw, hashlib.sha256(raw).hexdigest(), nonce=nonce, **options)
            for whole, cut in (("7" * 33, "7" * 32), ("none1234", "none")):
                for end in ("\n", "\r\n"):
                    with self.subTest(whole=whole, end=end, options=options):
                        self.assertEqual(read(head + (whole + end + "[").encode(), whole), expected)
                        for after in ("", "["):
                            with self.assertRaisesRegex(ValueError, "went on and ended"):
                                read(head + (cut + end + after).encode(), whole)
                        # A caller who asks for the cut one: the summary is the last line, so it is not known to be whole.
                        with self.assertRaisesRegex(ValueError, "went on and ended"):
                            read(head + (cut + end).encode(), cut)
            for nonce in ("", "none1", "NONE", "a b c d e", "7" * 65, "7" * 31 + "\n"):
                with self.subTest(asked=nonce, options=options), self.assertRaisesRegex(ValueError, "invalid expected nonce"):
                    read(head + f"{nonce}\r\n[".encode(), nonce)
        # The forms a caller may ask for are those the app keeps.
        rule = source("PlaybackFrameRange.h")
        self.assertIn('inline const char *noRunNonce() { return "none"; }', rule)
        self.assertIn("if( value.size() < 8 || value.size() > 64 ) return noRunNonce();", rule)

    def read(self, raw, **options):
        base = dict(sha256=hashlib.sha256(raw).hexdigest(), nonce=NONCE, width=1808, height=2268, pipeline="cpu",
                    engine_mode=1, pace="unpaced", presenter="none")
        return handoffs.audit(raw, **{**base, **options})

    # The last line of sol's first input on 3b10003d, whole.
    TIMING = PREFIX + ("playback_smoke.present_trace session=1 row=8,8,9,341.000,41.000,0.000,0.000,0.000,0.000,0.000,0.000,0.0000,"
                       "0.000,0,0,0,0.000,0,0.0000,0.000,0,0")

    def timed(self, last):
        """sol's nine-frame unpaced log with this last timing row: Play stops at 427.900 ms, the last hand-over is at 427.000."""
        lines = run(handed=[100_000 + 41_000 * i for i in range(8)] + [427_000])
        return [*(line.replace("stop_qpc_ms=428.000 ", "stop_qpc_ms=427.900 ") for line in lines[:-1]), last]

    def test_a_timing_row_cut_after_any_byte_gives_no_figure(self):
        lines = self.timed(self.TIMING)
        expected = audit(lines)
        self.assertEqual((expected["rows"], expected["timing_ids_checked"]), (9, True))
        self.assertEqual([expected["presentation_window"][name] for name in (
            "presented_fps_after_first_present", "timeline_fps_after_first_present")], [24.398] * 2)
        self.sweep(lines, len(lines) - 1, self.read, expected)
        # The same rows close a paced log that carries a timing trace.
        paced = [line for line in run() if "pace_unpaced" not in line]
        self.sweep(paced, len(paced) - 1, lambda raw: self.read(raw, pace="paced"), audit(paced, pace="paced"))

    def test_the_inputs_of_the_reviews_of_the_timing_row(self):
        # sol: the final 0 is gone. opus and fable: the same with the row of run(), and 12 re-syncs cut to 1.
        for name, whole in (("sol", self.TIMING), ("run", run()[-1]), ("twelve", self.TIMING[:-1] + "12")):
            lines = self.timed(whole)
            expected = audit(lines)
            self.assertEqual(expected["rows"], 9)
            for end in ("\n", "\r\n"):
                with self.subTest(name=name, end=end), self.assertRaises(ValueError):
                    self.read((end.join(lines)[:-1] + end).encode())

    def test_every_column_of_a_timing_row_holds_what_the_app_writes_there(self):
        # Another line follows here, so the columns alone decide.
        self.assertIn('"' + handoffs.TRACE_FORMAT + '"', source("PlaybackPresentTrace.h"))
        head, row = self.TIMING.split(" row=")
        columns, formats = row.split(","), handoffs.TRACE_FORMAT.split(",")
        self.assertEqual(len(columns), len(formats))
        def with_row(text):
            return audit(self.timed(f"{head} row={text}"))
        expected = with_row(row)
        for size in range(row.rindex(",") + 1):
            with self.subTest(size=size), self.assertRaises(ValueError):
                with_row(row[:size])
        for at, form in enumerate(formats):
            bad = ["", "x", columns[at] + "x", "x" + columns[at], "+1", "01", "nan", "inf", "1e3", "--1", "1.", ".5", "\u0661"]
            bad += ["1.5", "-1"] if form == "%d" else ["-", "1.5" if form != "%.0f" else "1.0", "-1."]
            for value in bad:
                with self.subTest(column=at, value=value), self.assertRaises(ValueError):
                    with_row(",".join([*columns[:at], value, *columns[at + 1:]]))
        # -1 is the app's unknown for ready, prev_end and last_adv.
        for at in (5, 12, 19):
            self.assertEqual(with_row(",".join([*columns[:at], "-1.000", *columns[at + 1:]])), expected)

    def test_generated_timing_rows_are_read_as_the_app_prints_them(self):
        # The oracle prints exact values with the app's own format string. Python and C print %d and %.Nf alike.
        import random
        rng = random.Random(1185)
        head = self.TIMING.split(" row=")[0]
        for _ in range(300):
            values = [rng.choice((0, 1, 12, rng.randint(0, 10**6))) if form == "%d" else rng.choice((-1.0, 0.0, rng.uniform(-50, 10**5)))
                      for form in handoffs.TRACE_FORMAT.split(",")]
            values[0], values[1], values[3] = 8, 8, 341.0
            row = handoffs.TRACE_FORMAT % tuple(values)
            with self.subTest(row=row):
                self.assertEqual(audit(self.timed(f"{head} row={row}"))["rows"], 9)
                at = rng.randrange(row.rindex(",") + 1)
                with self.assertRaises(ValueError):
                    audit(self.timed(f"{head} row={row[:at]}"))

    def test_a_tail_cut_inside_a_character_leaves_the_complete_part_readable(self):
        # sol's third finding on 3b10003d, and characters of two, three and four bytes. The app names its source file by path.
        texture = handoffs.PIPELINES[4]
        swaps = dict(pipeline=texture, presenter="cuda_amaze", require_swap_trace=True, require_stop_clock=True)
        bound = TheReadersTakeTheLinesAsTheAppFramesThem().bound()
        logs = [(run(), self.read), (run(pipeline=texture), lambda raw: self.read(raw, **swaps))]
        logs += [(bound, lambda raw, options=options: preparation.verify(raw, hashlib.sha256(raw).hexdigest(), nonce=NONCE, **options))
                 for options in self.MODES]
        tail = (smoke("gpu_window_swap_calls") + " (C:/build-\u00e9/\u20ac/\U0001f3ac/MainWindow.cpp:41317)").encode()
        for number, (lines, read) in enumerate(logs):
            for end in ("\n", "\r\n"):
                whole = (end.join(lines) + end).encode()
                expected = read(whole + tail + end.encode())
                for size in range(1, len(tail) + 1):
                    with self.subTest(log=number, end=end, size=size):
                        self.assertEqual(read(whole + tail[:size]), expected)
                # Inside a line that ends, such bytes refuse the log, in the reader's own words.
                for bad in (b"\xc3", b"\xe2\x82", b"\xf0\x9f\x8e", b"\xff"):
                    with self.subTest(log=number, end=end, bad=bad):
                        with self.assertRaisesRegex(ValueError, "a line of the log is not UTF-8") as caught:
                            read(whole + b"x" + bad + end.encode() + tail)
                        self.assertNotIsInstance(caught.exception, UnicodeDecodeError)

    def test_a_record_of_the_audit_in_the_last_line_is_never_counted(self):
        # Also one that only a check needs: a comparison record can be cut short as well.
        for tag, fields in (("frame", {}), ("cpu_dualiso_recon_scale_summary", {}), ("slip_summary", {}), ("summary", {})):
            line = smoke_joined(tag) if tag == "slip_summary" else smoke(tag, **fields)
            for end in ("\n", "\r\n"):
                with self.subTest(tag=tag, end=end), self.assertRaisesRegex(ValueError, "the log ends at"):
                    self.read((end.join([*run(), line]) + end).encode())

    def test_the_app_writes_a_line_after_every_needed_record(self):
        # The rule for the last line rests on this. finishPlaybackSmokeTelemetry() has no way out between a record and the next line.
        body = MAIN[MAIN.index("void MainWindow::finishPlaybackSmokeTelemetry( const char *reason )"):]
        body = body[:body.index("\n}\n")]
        for record, after in (("summary ", "summary_bad_frames "), ("handoff_batch ", "cpu_summary "), ("present_trace ", "cpu_summary "),
                              ("gpu_window_swaps ", "gpu_window_swap_calls ")):
            start = body.index(f'"playback_smoke.{record}')
            code = body[start:body.index(f'"playback_smoke.{after}')]
            with self.subTest(record=record):
                self.assertNotRegex(code, r"\n    (?:    )?(?:if\([^\n]*\) )?return;")
                # Written in the block of the record or in the one around it, not behind a condition of its own.
                statement = body[:start + len(code)].rindex("qInfo().noquote()")
                indent = len(body[:statement]) - body[:statement].rindex("\n") - 1
                self.assertEqual(indent, 8 if record == "gpu_window_swaps " else 4)

    def test_a_hand_over_row_or_a_swap_record_cut_after_any_byte_gives_no_figure(self):
        cpu = run(unpaced=False)
        texture = handoffs.PIPELINES[4]
        gpu = run(pipeline=texture, unpaced=False)
        swaps = dict(pipeline=texture, presenter="cuda_amaze", pace="paced", require_swap_trace=True, require_stop_clock=True)
        for name, lines, at, options, record, ends in (
                ("hand-over row", cpu, len(cpu) - 1, dict(pace="paced"), "handoff_batch session=1 first=8 ", True),
                ("swap row", gpu, len(gpu) - 2, swaps, "swap_batch session=1 first=8 ", False),
                ("swap totals", gpu, len(gpu) - 1, swaps, "gpu_window_swaps session=1 ", True)):
            self.assertIn("playback_smoke." + record, lines[at])
            def read(raw, options=options):
                return self.read(raw, **options)
            # The swap totals follow the last swap row, so no log that ends at that row is read.
            with self.subTest(name=name):
                self.sweep(lines, at, read, audit(lines, **options) if ends else None)

    def test_a_whole_log_reads_the_same_with_later_lines_and_with_either_line_end(self):
        lines = TheReadersTakeTheLinesAsTheAppFramesThem().bound()
        later = [PREFIX + "interaction_trace event=play.toggled.end checked=0 position=9", PREFIX + "an unrelated message"]
        for options in self.MODES:
            expected = PreparationLinesOfTheCurrentSource().verify(lines, **options)
            for end in ("\n", "\r\n"):
                for tail in (next_line(lines) + end, end.join(later) + end, later[1], later[0][:-20]):
                    raw = (end.join(lines) + end + tail).encode()
                    with self.subTest(end=end, tail=tail, options=options):
                        self.assertEqual(preparation.verify(raw, hashlib.sha256(raw).hexdigest(), nonce=NONCE, **options), expected)
        expected = audit(run())
        for end in ("\n", "\r\n"):
            for tail in (next_line(run()) + end, PREFIX + "an unrelated message" + end, PREFIX + "an unrel"):
                raw = (end.join(run()) + end + tail).encode()
                with self.subTest(end=end, tail=tail):
                    self.assertEqual(self.read(raw), expected)


if __name__ == "__main__":
    unittest.main()
