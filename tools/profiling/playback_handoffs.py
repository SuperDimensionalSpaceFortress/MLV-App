"""Read one independently verified smoke log and audit its renderer selections.

This reader judges logs written by this app. It checks the contradictions it lists, not every possible one. A log that
was changed or written by hand is outside what it promises, so pin the log's hash.

Supply the launcher's expected nonce in its own letter case, the retained log's SHA-256, native buffer
dimensions before de-squeeze, expected GpuPlaybackPipelineStatus and engine
setting. Unpaced runs also need the timing trace and the unpaced receipt.
The app writes this record only with frame telemetry and
MLVAPP_PLAYBACK_FRAME_HANDOFFS=1. Never start playback to repair missing evidence. This diagnostic
reads a bounded local file and writes only a summary to stdout. It does not
award benchmark credit or certify scanout. New logs count CPU kernel
completions on the render thread separately from raw RGB cache hits.
Use --require-cpu-observations on CPU runs to reject missing observations,
ambiguous traces, an unexpected kernel, or a run consisting only of cache
hits. A cache hit says nothing about the original debayer algorithm.
cpu_run is "amaze" or "bilinear" only when every frame ran that kernel in this
Play, "mixed" when frames differ (for example a cached first frame).
Quote cpu_observations with it; a mixed run is not an AMaZE or bilinear run.
--require-swap-trace joins verbose GPU window events or a complete post-stop
swap ring to submissions. A wrapped ring or counters alone cannot establish
this mapping. Stop-gate time includes end-of-session logging. Only interior
intervals identify a pair of frame sources. Never change the timing
arm's logging settings for this check, as synchronous logging affects cadence.
The ring holds 2048 swaps while the record holds 4096 frames. So with the per-swap log lines off
(MLVAPP_PLAYBACK_SMOKE_TELEMETRY_DISABLE_FRAME_LOG) a Play of more than 2048 window swaps has no ring (rows=0), and this flag
refuses it.
For new GPU runs use --require-swap-trace --require-stop-clock, and leave painting at the submission on. The nested
playback_window measures first swap through Play stop, including a genuine
terminal pause. The original gate-based metrics also include summary overhead.
Play stop is the moment Play was switched off, or the moment the session closed when Play went on
for window captures. Work the app does between the two is in the gate time, not in the pause. What it does before it
switches Play off (the toolbar Stop's seek, the audio fence) is still in the pause, as Play is then still on.
A frame first painted after Play stop is outside playback_window; painted_after_play_stop counts such frames.
A tick of the last frame's own finish can stop Play. The app then still writes that frame's row, so its count time lies after
the stop and its hand-over before it. The finish-part timings of that one frame are missing from the app's averages.
presentation_window runs from the first hand-over to Play stop, and its presented rate counts the hand-overs in it. Both use
handoff_us of each row. That is a clock read right after the swap returned when the app paints at the submission, and right after
the presenter returned otherwise; how late such a reading can be is said below, at the time of a swap. handoff_at_swap of each
row says which (1 or 0). These are two moments of one frame, so compare only figures of the same kind: first_present_time names the kind of the first hand-over, and a presented rate is given
only when all rows are of that kind. A log with rows of both kinds gives null for the rate. An older log that does not say the
kind gives null for the window as well. unknown_handoff_times gives the reason for these and the next two cases. The app's own first_present_ms,
paced_elapsed_ms and rates run from the time a frame was counted, which is later; they are checked, not reported.
submitted_after_play_stop counts frames handed over after the stop, which the rate leaves out. When a hand-over falls in the
microsecond of the stop or the next one, the log does not say which came first, and that count and both rates are null. With
--require-swap-trace the row and the swap record hold one reading of the clock for one return, each rounded on its own. What one
of them leaves open, both do.
A log without handoff_us gives null for all of these, whatever other times it holds.
A frame whose render failed was handed over without a picture. render_failed of its row says so (1 or 0). Such a row is the issue
render_failed, render_failed_frames names the frame, and it is no delivery: presented_fps_after_first_present counts the good
hand-overs of the window less one, wherever the failed ones stand, and the rates of new frames in window_swap_trace count the good
ones only. The window itself, the gaps and the counts of swaps and rows still hold every hand-over. An older log does not say
which renders failed. That is not a run without failures: render_failed_frames and these rates are then null, and
unknown_render_status gives the reason. The app does not count a frame that it already knows to be unreadable as a failed render. It shows
such a frame black when no other can stand in, and names it in a line playback.bad_frame. Such a row is the issue known_unreadable: the
row and that line disagree, so render_failed_frames and these rates are null then too. Lines before Play count as well, as the app names
a frame once. A frame that it calls unreadable only after the close says nothing of a row.
That line does not say which clip it is about. The lines around it can: clip_lifecycle.free, which the app writes at each change of the
clip when its trace is on, and open_generation in look_assist.dynamic.sample_complete and play.triggered.end, the number of the clip that is
open. Only a report that they tie to this Play's clip is the issue known_unreadable. A report during Play that they leave open is no issue,
but render_failed_frames and these rates are null, and unknown_render_status says that it cannot be placed. A report before Play that they
leave open does not count against this Play. unplaced_unreadable_frames names the frames of the rows that such a report could mean: look
there before a rate is quoted, as the app can name a frame of this clip before Play.
timeline_fps_after_first_present is slider travel from the first count to the stop, because the app measures the travel of
the first wait at that count. Travel that repays that wait after the first count is in it. The app leaves it out of its own figure
of this name and adds it to first_present_catchup_frames; slip_summary says how much it was.
It is the net travel between the two moments. A slider that was moved back in between and stands further on at the close counts as
its net way, and a stop that puts the slider back on the last frame shown takes those frames off.
When it is null, unknown_timeline_travel gives the first of these reasons that holds.
The log does not hold what the figure needs: "the log does not say when a frame was handed over", "the log does not say where Play
started", "the log does not say where the slider stood at the close", "the log does not say how much of the catch-up came after the first
count" (slip_summary says it).
The travel up to the first count has no known size or side: "the app put the slider back into the cut and left that out of the travel,
and the log does not say when" (timeline_delta is then not the way from start_position to current_position; the same holds for a
slider put onto the last frame of the cut), "the log holds two values for the slider's way up to the first count", "the slider stood
before the start position of Play at the close", "the slider or a display number was before the start position of Play", "the slider
stood further on at the first count than at the close".
The travel is read when the session closes and need not be the one up to the stop, or there is no time to divide by: "a frame was
handed over in the microsecond of the stop or the next one", "a frame was handed over after the stop", "the stop is less than 2
microseconds after the first count" (the smallest interval that gives a figure), "the log does not say where cut-in stood at the
close", "the log does not say whether cut-in moved during Play", "cut-in moved during Play" (also when it was put back), "the slider
stood on cut-in at the close, where the toolbar Stop puts it", "the slider stood before the last frame shown at the close".
The last reason: "cut-in is not the first frame of the clip, so two corrections by the app that cancel each other would not show". Such a
pair turns the side of the first travel round and leaves the rest of the log as it is. The app moves the slider forward only from before
cut-in, so with cut-in on 1 there is no such pair. A slider that had not moved up to the first count has no side, and gives a figure all
the same.
The app writes the size of the travel up to the first count, not its side, in first_present_catchup_frames less the part after that
count. Three other places can hold it: timeline_delta_at_first_present in slip_summary, and the first row of the timing trace and the
first of the frame records of a HEAVY arm, which name the slider position of every count. This reader does not choose between them: when
one differs from the catch-up there is no figure, and the reason names both values.
The same holds for every other record that states a place or a way of the slider. When two of them differ about one moment, the reason is
"the log holds two values for one place or way of the slider", with the records and both values. At the start of Play: source_start_frame
of the summary and the lines that switch Play on. At a count: the frame record and the timing trace. At the close: the line that
switches Play off. For the way from the start to the close: timeline_advance_by_path, and for the part after the first count:
timeline_frames_after_first, both of slip_summary. A line that the app writes during Play at another moment and that names the slider's
place, or the frame it asks for, counts only when that is before the start position. So does the place in the record of an audio start
of the legacy way. drop_pos_before does not: it is a cursor that a Play of every frame can leave where it was.
test_playback_log_lines_from_source.py holds the list of these fields, and the reason for each one that is left out.
Without the frame records and the trace the figure rests on the catch-up alone, or on it and slip_summary. A slider that was put back
during the first wait and moved on again before any frame there was shown is then not noticed, and the figure is too low. The trace or
a frame record without the catch-up gives no figure.
The render_input of a row is not a place of the slider: a frame that stands in for a damaged one is the issue substituted, and leaves
this figure as it is. The app's own figure of this name ignores the direction. It is checked against the app's own arithmetic only, and
never reported.
Qt can repaint the frame of before Play until the first new one is painted. Its serial is below start_serial. Such swaps
are checked with the app's totals and then left out of every figure; repaints_before_first_frame counts them.
The time of a swap is a clock that the app reads after the swap returned, as a program cannot read it in the return itself. For
a swap that the app makes itself it reads the clock right after that return, before any other work (at_return=1). Such a reading
is never early. It is late by as long as the thread was stopped in between, which is normally nothing that can be seen in the
log, and the log cannot show it when it happens. So a single gap can be too long or too short by such a stop, and every figure
that stands on that time moves with it: one outlier gap alone is no proof of a late frame. For a swap that Qt makes on its own
(with MLVAPP_GPU_WINDOW_PAINT_PER_SUBMIT=0 all but those of a window capture) the app has only a later signal, and other work can run in between, so
that time is late by an unknown amount (at_return=0). Figures of the swaps come from times with at_return=1 only. The first swap
is unknown when its own time is not such a one, every figure of the gaps and rates of new frames when the time of any new frame is
not, and those of all swaps when the time of any swap is not. They are then null, and unknown_swap_times gives the reason. The figures up to Play stop are also null when a new frame is dated in the
microsecond of the stop, by its swap or by its row, as the log does not say which came first. An older log does not say it for any
swap, so there all of them are null.
A null figure is unknown; take it from no other field.
A record is read only from a line that ends. What follows the last line end is not looked at, so a record that was still
being written counts as missing. A log whose last line is a record of this audit is refused: the app writes more after each of
them, so such a log was cut off, and a number that lost its last digits looks like a whole one.
These contradictions are refused: a scale clamp that is off but names a requested scale, a frame record
(HEAVY arm) that differs from its row, a run identity with another native rate or another render size, a summary of
reduced reconstruction, a window-capture close with an earlier stop, swap summary times that are not its events' times, and, with
--require-swap-trace, a row that names another return of its own swap than the swap record.
The outer before/after IDs describe only the largest gap between frames.
playback_window.longest_gap identifies the first maximum through Play stop,
with no following frame for a terminal pause. Equal maxima are counted at logged precision.
Count intervals spanning at least two native periods separately from skipped
source IDs. The decimals of a logged time are how it is printed, not how close it is to the return that it dates.
source_jump_timing counts missing IDs across each long interval,
on the next new frame if its interval is shorter, or elsewhere. The first
largest forward jump includes both intervals when available. Repaints and
the stop tail have no source transition. The log gives the native rate to 0.001 fps and the times to 0.001 ms. An interval so
close to two periods that this rounding decides makes the count of long intervals null, and the three counts of missing IDs
when one of them depends on it. This diagnostic excludes startup and logging and has no pass threshold.

For matched comparisons pass --expect-play START NATIVE_FPS DROP_FRAME using
the planned frame, three-decimal source rate and intended drop mode (0 or 1).
This checks the settings at Play and first delivered source, including in
unpaced runs where the nominal source rate is not a throughput measurement.
Independently verify the clip, preparation, segment duration and log binding.

The app times one Play per process and names it in playback_smoke.measured_session. The log must
hold exactly one such marker, for session 1. A Play that ends in window captures closes with
reason=visual-capture, any other with play-stop.
Presenter amaze_texture is the separate GPU AMaZE texture route. It can run on CUDA or OpenGL
compute, so it is never counted as cuda_amaze or gl_amaze.
The image size is the one the renderer declared. On a GPU texture route no CPU image of that size
need exist, so image_buffers stays unverified.
"""
import argparse
import collections
import hashlib
import json
import re
from pathlib import Path


COLUMNS = ("serial,display,request,render_input,image_w,image_h,"
           "recon_texture_w,recon_texture_h,scale,pipeline,engine_mode,texture_presenter")
CPU_COLUMNS = COLUMNS + ",cpu_observation"
TIMED_COLUMNS = CPU_COLUMNS + ",handoff_us"
KIND_COLUMNS = TIMED_COLUMNS + ",handoff_at_swap"
RENDER_COLUMNS = KIND_COLUMNS + ",render_failed"
HANDOFF_TIMES = ("presenter_return", "swap_return")     # by handoff_at_swap
NO_SIDE = "a frame was handed over in the microsecond of the stop or the next one"
HIDDEN = "cut-in is not the first frame of the clip, so two corrections by the app that cancel each other would not show"
SWAP_COLUMNS = "serial,qpc_ms,presented_serial,valid"
CPU_OBSERVATIONS = ("unobserved", "bilinear", "amaze", "cache", "ambiguous")
PRESENTERS = ("none", "cuda_direct", "cuda_retained", "cuda_bridge", "gl_compute", "bilinear", "unknown", "amaze_texture")
EXPECTED = {"none": {0}, "cuda_amaze": {1, 2, 3}, "gl_amaze": {4}, "bilinear": {5}, "amaze_texture": {7}}
PIPELINES = ("cpu", "gpu_preview", "gpu_recon_readback", "gpu_texture_readback",
             "gpu_texture_no_readback")
TRACE_COLUMNS = ("i,frame,pos,t,iv,ready,uil,draw,render,queue,grab,credit,prev_end,ticks,busy,pred,max_tick_gap,"
                 "adv,adv_frames,last_adv,last_tick_diff,audio_syncs")
# The app's own format of these columns. A value with decimals is also read as a plain whole number.
TRACE_FORMAT = "%d,%d,%d,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.4f,%.3f,%d,%d,%d,%.3f,%d,%.4f,%.3f,%.0f,%d"
WHOLE = "(?:0|[1-9][0-9]*)"
TRACE_VALUE = {"%d": WHOLE, "%.0f": "-?" + WHOLE, "%.3f": f"-?{WHOLE}(?:[.][0-9]{{3}})?", "%.4f": f"-?{WHOLE}(?:[.][0-9]{{4}})?"}
TRACE_ROW = re.compile(",".join(TRACE_VALUE[form] for form in TRACE_FORMAT.split(",")))
# Records about the same Play that have no fixed place in the stream. check_side_records() compares some of their fields.
SIDE = ("frame", "run_identity", "slip_summary", "cpu_dualiso_recon_scale_summary", "gpu_dualiso_recon_scale_summary")
TAGS = ("start", "measured_session", "summary", "pace_unpaced", "pace_summary", "gpu_summary", "handoffs", "handoff_batch",
        "present_trace_header", "present_trace", *SIDE)
MARKER = re.compile(r"playback_smoke\.(" + "|".join(TAGS) + r")\b")
VERBOSE = re.compile(r"playback_smoke\.(" + "|".join(TAGS) +
                     r"|swap_ring|swap_batch|gpu_window_swaps)\b|(gpu_window\.swap)\b")
PREFIX = re.compile(r"^\[[0-9T:.Z-]+\] \[(INFO|WARNING)\] \[[^]\r\n]+\] $")
# Time, level and thread: what stands before a message, whatever the level.
MESSAGE = re.compile(r"(?:\[[^]\r\n]*\] ){3}")
FIELD = re.compile(r' ([a-zA-Z0-9_]+)=("[^"\r\n]*"|[^\s"]*)(?= |$)')
# The source location the app's log writer appends when Qt knows it (LogLineField.h, locationSuffix).
LOCATION = re.compile(r" \([^\r\n]+\.(?:c|cc|cpp|h|hpp|m|mm):[1-9][0-9]*\)")
LOCATED = re.compile(LOCATION.pattern + r"\Z")
# 4096 frames of a HEAVY arm, at about 12 to 16 KB of log for each, with room to spare.
LIMIT = 128 * 1024 * 1024
TWICE = "the log holds two values for one place or way of the slider"
# The lines besides the audited records that name the slider's place, or the one the app asks for: these fields in any line, and more in some.
# drop_pos_before is none of them: a Play that shows every frame leaves that cursor where it was. The same line names the slider in position.
PLACE = {"position", "position_before", "position_after", "current_frame"}
SOUND = "playback_smoke.audio_start"
PLACE_IN = {"playback.av_sync": {"timeline"}, "draw_frame.request": {"requested_frame"}, "draw_frame.lookahead_reuse": {"requested_frame"},
            "draw_frame.lookahead_request": {"origin"}, "draw_frame.lookahead_skip_existing": {"origin"},
            "draw_frame.prune_lookahead": {"target"}, "draw_frame_ready.prune_lookahead": {"target"}, "draw_frame_ready.drop_lookahead": {"target"},
            "play.request_frame_repaired": {"requested_before", "requested_after"},
            "play.request_frame_repair_disabled": {"requested_before", "requested_after"}, SOUND: {"sync_frame", "seek_frame"},
            **{"look_assist." + name: {"frame"} for name in (
                "setSliders.begin", "setSliders.end", "setSliders.defer_until_frame_ready", "toggle.begin", "toggle.end",
                "toggle.defer_until_frame_ready", "dynamic.toggle", "apply.raw_levels", "apply.resume_after_play_stop")}}
STATED = re.compile(" (" + "|".join(sorted(PLACE.union(*PLACE_IN.values()))) + r")=(-?[0-9]+)(?:\.[0-9]+)?(?= |$)")
NAMED = re.compile(r"(?:interaction_trace event=)?([A-Za-z0-9_.]+)(?= )")
QUOTED = re.compile(r'"[^"]*"')
SWITCH = "play.toggled.begin"
UNREADABLE = re.compile(r"interaction_trace event=playback\.bad_frame frame=([0-9]+)(?= )")
# The lines that name the clip that is open when they are written, by the number the app gave it.
NAMES_CLIP = ("look_assist.dynamic.sample_complete", "play.triggered.end")
OPENED = re.compile(r" open_generation=([0-9]+)(?= |$)")
STARTING = ("play.toggled.end","play.triggered.begin", "play.triggered.end")     # written in the call that starts Play
ADVANCE = re.compile(r"drop_tick:(-?[0-9]+)/whole_frame:(-?[0-9]+)/loop_wrap:(-?[0-9]+)/other:(-?[0-9]+)")


class Places:
    """What the lines besides the audited records say of the slider: seen holds (field and line, place) at any moment of Play, started and
    closed hold (line, place) at its two ends. before and during hold what the lines up to the close say of clips, in their order: that one
    was closed ("closed", None), which one is open ("open", its number) and that the app called a frame unreadable ("unreadable", frame)."""
    def __init__(self):
        self.seen, self.started, self.closed, self.before, self.during = [], [], [], [], []

    def note(self, line, name, text, start, previous):
        """Take what a line says of clips. The app numbers the clips that it opened, from 1 on, and never goes back."""
        unreadable, opened = UNREADABLE.match(line, start), OPENED.findall(text) if name in NAMES_CLIP else []
        what = (("unreadable", int(unreadable[1])) if unreadable else ("closed", None) if name == "clip_lifecycle.free" else
                ("open", int(opened[0])) if len(opened) == 1 else None)
        if what is None or previous not in (None, "start", "gpu_window.swap"):
            return
        if name in STARTING and previous and not self.during:
            self.before.append(what)            # written in the call that starts Play, so it names the clip at the start itself
        (self.during if previous else self.before).append(what)

    def unreadable(self):
        """The frames that the app called unreadable up to the close, as three sets. The first holds those of this Play's clip. The second
        holds those that may be of it, and were named during Play, or belong to a Play in which the clip changed. The third holds those
        named before Play that nothing ties to this clip. A frame of a clip that was closed before Play is in none.

        The app writes each change of the clip when its trace is on. Else only the numbers in other lines tell: they never fall, so a
        report and the start of Play are of one clip when the lowest number of the earlier one is the highest of the later one."""
        own, unplaced, unknown, early = set(), set(), set(), []
        traced = any(what == "closed" for what, _ in self.before + self.during)
        numbers = [number for what, number in self.during if what == "open"]
        changed = any(what == "closed" for what, _ in self.during) or len(set(numbers)) > 1
        lowest = 1
        for what, value in self.before:
            if what == "closed":
                early = []
            elif what == "open":
                lowest = value
            else:
                early.append((value, lowest))
        for frame, least in early:
            if traced or numbers and least == numbers[0]:
                (unplaced if changed else own).add(frame)
            else:
                unknown.add(frame)
        highest = None
        for what, value in reversed(self.during):
            if what == "open":
                highest = value
            elif what == "unreadable":
                (own if not changed and (traced or highest == lowest) else unplaced).add(value)
        return own, unplaced, unknown

    def read(self, line, previous):
        """Take the places a line names. previous is the audited record before it, and None before the start of Play."""
        head = MESSAGE.match(line)
        named = NAMED.match(line, head.end()) if head else None
        if not named:
            return
        # The path of the source location is no part of the message, whatever a build folder is called.
        name, text = named[1], LOCATED.sub(" ", QUOTED.sub('""', line[named.end():]))
        self.note(line, name, " " + text, head.end(), previous)
        if previous is None:
            counts = name == SWITCH
        elif name == SOUND:
            # Written after the close. Only the legacy way starts the sound where the slider stands; the others name frames that were shown.
            counts = " mode=legacy " in text
        else:
            counts = previous in ("start", "gpu_window.swap")
        if not counts:
            return
        fields = PLACE | PLACE_IN.get(name, set())
        stated = [(field, int(place)) for field, place in STATED.findall(text) if field in fields]
        places, on = [(name, place) for _, place in stated], " checked=1 " in text
        if previous is None:
            # The last such line belongs to this Play, if it switches Play on.
            self.started = places if on else []
            return
        self.seen += [(f"{field} of {name}", place) for field, place in stated]
        if on and name in STARTING:
            self.started += places
        if name == SWITCH and " checked=0 " in text:
            self.closed += places


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def number(text, maximum=2**64 - 1):
    require(re.fullmatch(r"0|[1-9][0-9]{0,19}", text) is not None, "invalid unsigned integer")
    value = int(text)
    require(value <= maximum, "out of range")
    return value


def physical_lines(raw):
    """Every line that ends, and whether more than line ends follows it. A line cut short is the last one of its file, whoever added
    its line end, so a record that is needed counts only when something follows it. The app writes on after each such record."""
    # Only LF and CRLF terminate a record. Other separators must stay
    # attached to the fields they would otherwise hide from the validator.
    # What follows the last line end is not a whole line, or even whole characters, so it goes before the bytes are decoded.
    try:
        lines = re.split(r"\r?\n", raw[:raw.rfind(b"\n") + 1].decode("utf-8-sig"))[:-1]
    except UnicodeDecodeError:
        raise ValueError("a line of the log is not UTF-8") from None
    followed = raw.rstrip(b"\r\n").count(b"\n")
    return [(line, i < followed) for i, line in enumerate(lines)]


def record_fields(line, offset):
    """Read the fields from offset on, and say where they end. Only a source location may follow them."""
    fields, names = {}, set()
    while offset < len(line) and not LOCATION.fullmatch(line, offset):
        field = FIELD.match(line, offset)
        require(field and field[1].lower() not in names, "invalid or duplicate field")
        fields[field[1]] = field[2]
        names.add(field[1].lower())
        offset = field.end()
    return fields, offset


def record_at(line, marker, may_warn=None):
    """The record a line holds, read from the start of its message; both checkers select their records here. Text further on,
    a quoted path for one, is never a record. A record at the start of a message must be framed as the app frames it: as
    information, and the one record named may_warn also as a warning."""
    head = MESSAGE.match(line)
    match = marker.match(line, head.end() if head else 0)
    if match:
        framing = PREFIX.fullmatch(line[:match.start()])
        require(framing and (framing[1] == "INFO" or may_warn and line.startswith(may_warn + " ", match.start())),
                "unexpected log framing")
    return match


def records(raw, marker=MARKER, side=None, places=None):
    """Ignore unrelated messages, but for the slider's place, which goes into places. A record of the audited kinds with a bad or repeated
    field is refused, never skipped. SIDE records are put in side."""
    previous, measured = None, False
    for line, followed in physical_lines(raw):
        match = record_at(line, marker)
        if not match:
            if places is not None:
                places.read(line, previous)
            continue
        tag = match[match.lastindex]
        require(followed, f"the log ends at {tag}, which may be cut short")
        require(line[match.end():].startswith(" "), "missing field separator")
        fields, _ = record_fields(line, match.end())
        if tag == "measured_session":
            # Written once, after the timed Play has started and before its summary.
            require(fields == {"id": "1"} and not measured and previous in ("start", "gpu_window.swap"),
                    "the audited Play is not the measured one")
            measured = True
            continue
        require(fields.get("session") == "1", "expected one smoke session")
        if tag in SIDE:
            if side is not None:
                side.append((tag, fields))
            continue
        previous = tag
        yield tag, fields
    require(measured, "the log names no measured Play")


def check_nonce(fields, record, nonce, reason):
    """Both checkers bind a record to its launch here. The app keeps the letter case of the nonce, so another case is another run. It
    writes the nonce last in each record that has one, so a field after it is not the app's."""
    found = fields.get("run_nonce")
    require(found == nonce, f"{reason}: run_nonce of playback_smoke.{record} is {'missing' if found is None else ascii(found)[:80]}, "
                            f"expected {ascii(nonce)}")
    require(list(fields)[-1] == "run_nonce", f"{reason}: run_nonce is not the last field of playback_smoke.{record}")


def thousandths(value):
    require(re.fullmatch(r"(?:0|[1-9][0-9]{0,19})\.[0-9]{3}", value), "invalid fixed-point field")
    return int(value.replace(".", ""))


def checked_fps(value, intervals, span_us, rounding_us):
    # Cross-multiply to keep the producer's half milli-fps rounding separate
    # from the error in the independently rounded clocks and tail gap.
    rate = thousandths(value)
    require(span_us > rounding_us
            and abs(rate * span_us - intervals * 1_000_000_000)
            <= rate * rounding_us + (span_us + rounding_us + 1) // 2,
            "inconsistent reported rate")
    return rate / 1000


def travel_fps(value, frames, span_us):
    if frames:
        return checked_fps(value, frames, span_us, 1)
    require(value == "0.000", "inconsistent timeline movement")
    return 0.0


def unknown_travel(start, end, delta, first, others, twice, earliest):
    """Why the log does not give the slider's net travel from the first count to the close, or None. start is its position at Play and end
    the one at the close, both as text, delta its signed travel up to the close, first the size of its travel up to the first count, others
    what other records say that travel was, by name, twice the first moment or way with two values, or None, and earliest the lowest place
    the log shows, with the record that names it. A slider that was never before the start was past it at the first count, so first then has
    a direction. That holds only when travel and position tell the same: the app takes its own corrections of the position out of delta
    and first."""
    if start is None:
        return "the log does not say where Play started"
    if end is None:
        return "the log does not say where the slider stood at the close"
    if number(end) - number(start) != delta:
        return "the app put the slider back into the cut and left that out of the travel, and the log does not say when"
    if first is None:
        return "the log does not say how much of the catch-up came after the first count"
    for name, travel in others.items():
        if abs(travel) != first:
            return f"the log holds two values for the slider's way up to the first count: the catch-up says {first}, {name} says {travel}"
    if twice:
        return f"{TWICE}: {twice}"
    if delta < 0:
        return f"the slider stood before the start position of Play at the close: the summary says {end}, Play started on {start}"
    if earliest[1] < number(start):
        return f"the slider or a display number was before the start position of Play: {earliest[0]} says {earliest[1]}, Play started on {start}"
    return "the slider stood further on at the first count than at the close" if delta < first else None


def not_the_stop(end, last, after, counted, cut_in, cut_in_unknown):
    """Why the slider's place at the close, end, need not be its place at the stop, or why there is no time to divide by, or None. last is
    the last frame shown, after the number of frames handed over after the stop, or None when the log does not say, counted the time from
    the first count to the stop, and cut_in_unknown why cut_in is None."""
    if after is None:
        return NO_SIDE
    if after:
        return "a frame was handed over after the stop"
    if counted <= 1:
        return "the stop is less than 2 microseconds after the first count"
    if cut_in is None:
        return cut_in_unknown
    if end == cut_in:
        return "the slider stood on cut-in at the close, where the toolbar Stop puts it"
    return "the slider stood before the last frame shown at the close" if end < last else None


def beside_stop(told, stop):
    """Whether a hand-over time leaves open on which side of the stop it lies. The two times are rounded on their own."""
    return stop <= told <= stop + 1


def two_values(summary, timing, places, heavy, positions, after_first, way):
    """The first moment, or way between two moments, for which two records name different values, in words, or None. heavy holds the slider's
    place by count in the frame records, positions that of every count in the timing trace, and after_first and way what the slip summary
    says of the ways. The app reads both values of a moment in one call, so a difference shows that one is wrong, not which."""
    start, end = summary.get("start_position"), summary.get("current_position")
    if start is not None:
        began = [("source_start_frame", summary["source_start_frame"])] if "source_start_frame" in summary else []
        for name, place in began + places.started:
            if str(place) != start:
                return f"at the start of Play start_position says {start}, {name} says {place}"
    for count, place in enumerate(positions, 1):
        if heavy.get(count, place) != place:
            return f"at count {count} the frame record says {heavy[count]}, the timing trace says {place}"
    if end is not None:
        for name, place in places.closed:
            if str(place) != end:
                return f"at the close current_position says {end}, {name} says {place}"
    if None not in (way, start, end) and way != number(end) - number(start):
        return f"from the start to the close the positions say {number(end) - number(start)}, timeline_advance_by_path says {way}"
    # This is the app's own arithmetic on sizes, as for its rate of this name.
    left = max(0, number(summary.get("timeline_delta_abs", "")) - number(timing.get("first_present_catchup_frames", "")))
    if after_first not in (None, left):
        return f"after the first count the catch-up leaves {left}, timeline_frames_after_first says {after_first}"
    return None


def presentation_window(summary, timing, n, clock, handed, kinds, failed, cut_in, cut_in_unknown, repaid, others, twice, earliest,
                        swap_beside_stop):
    """Audit the application's first-present clock separately from GPU swaps.

    The app's own paced span and rates start where the first frame was counted and run to the close of the session, after
    the work that stopping does. They are only checked. What is reported runs from the first hand-over to Play stop. handed
    holds the hand-over times on the Play clock, and is empty for a log without them. kinds holds the handoff_at_swap of each, and is
    empty for a log that does not say it. failed says of each row whether its render failed, and is None for a log
    that does not say it. cut_in is the first source frame of the cut, from 0, or None for the reason in cut_in_unknown. repaid is the part
    of the app's catch-up made after the first count, or None when the log does not say. others, twice and earliest are those of
    unknown_travel().
    swap_beside_stop says that the swap record leaves the side of a hand-over open, whatever its row says.
    A figure the log cannot date is None, never a guess, and every rate that is None has a reason in the report."""
    elapsed = thousandths(summary.get("elapsed_ms", ""))
    first = thousandths(timing.get("first_present_ms", ""))
    span = thousandths(timing.get("paced_elapsed_ms", ""))
    require(summary.get("first_present_ms") == timing["first_present_ms"]
            and span > 1 and abs(elapsed - first - span) <= 1, "inconsistent presentation window")
    native = thousandths(summary.get("native_fps", ""))
    target = thousandths(timing.get("pace_fps", ""))
    require(native > 0 and target > 0 and summary.get("pace_fps") == timing["pace_fps"]
            and summary.get("fps_override") in ("0", "1"), "inconsistent pace settings")
    checked_fps(timing.get("presented_fps_after_first_present", ""), n - 1, span, 1)
    catchup = number(timing.get("first_present_catchup_frames", ""))
    moved = number(summary.get("timeline_delta_abs", ""))
    require(summary.get("timeline_delta") in ((str(moved), f"-{moved}") if moved else ("0",))
            and summary.get("skipped_or_unpresented_frames") == str(max(0, moved - n)), "inconsistent timeline travel")
    checked_fps(summary.get("presented_fps", ""), n, elapsed, 1)
    travel_fps(summary.get("timeline_fps", ""), moved, elapsed)
    # The app subtracts two distances without their direction. This checks what it wrote, not whether that is the travel.
    travel_fps(timing.get("timeline_fps_after_first_present", ""), max(0, moved - catchup), span)
    require(repaid is None or repaid <= catchup, "more catch-up after the first frame than in all")
    lead = window = after = presented = timeline = None
    extra = {}
    undated, travel_unknown = [], "the log does not say when a frame was handed over"
    if not handed:
        undated.append(travel_unknown)
    else:
        start, stop, _ = clock
        lead, window = handed[0] - start, stop - handed[0]
        require(window > 1, "Play stopped before the first present")
        if swap_beside_stop or any(beside_stop(t, stop) for t in handed):
            undated.append(NO_SIDE)
        else:
            after = sum(t > stop for t in handed)
            if failed is not None:
                good = sum(t <= stop and not bad for t, bad in zip(handed, failed))
                presented = round(max(0, good - 1) * 1_000_000 / window, 3)
        # The travel is read when the session closes, after the stop. In the app one unbroken call leads from the stop to
        # that read. Only the toolbar Stop moves the slider, to cut-in, just before it switches Play off. A slider that
        # stands there says nothing.
        counted = stop - start - first
        position = summary.get("current_position")
        to_first = None if repaid is None else catchup - repaid
        travel_unknown = (unknown_travel(summary.get("start_position"), position, int(summary["timeline_delta"]), to_first, others,
                                         twice, earliest)
                          or not_the_stop(number(position), number(summary["last_presented_frame"]), after, counted, cut_in, cut_in_unknown)
                          # to_first is a size. The app moves the slider forward only from before cut-in (advanceDropFrameTick), and a
                          # later move back by as much hides that. No place is before the first frame of the clip.
                          or (HIDDEN if cut_in and to_first else None))
        if not travel_unknown:
            timeline = round((moved - to_first) * 1_000_000 / counted, 3)
        if len(set(kinds)) != 1:
            # The count and the travel stand: the app stops Play on the same thread, so a stop never falls between the two moments of a frame.
            presented = None
            undated.append(
                f"{sum(kinds)} of {n} hand-over times are the return of the swap, the others the return of the presenter" if kinds else
                "the log does not say whether a hand-over time is the return of the swap or of the presenter")
    if travel_unknown:
        extra["unknown_timeline_travel"] = travel_unknown
    if undated:
        extra["unknown_handoff_times"] = "; ".join(undated)
    return dict(play_to_first_present_ms=lead / 1000 if kinds else None, first_present_to_stop_ms=window / 1000 if kinds else None,
                window_end="play_stop" if kinds else None, first_present_time=HANDOFF_TIMES[kinds[0]] if kinds else None,
                submitted_after_play_stop=after,
                presented_fps_after_first_present=presented, timeline_fps_after_first_present=timeline,
                first_present_catchup_frames=catchup, native_fps=native / 1000,
                configured_pace_fps=target / 1000, fps_override=summary["fps_override"] == "1", **extra)


def p95(samples):
    return sorted(samples)[(95 * len(samples) - 1) // 100]


def ring_events(header, take):
    n = number(header.get("rows", ""), 2048)
    marked = header.get("cols") == SWAP_COLUMNS + ",at_return"
    require(n > 0 and header.get("seen") == str(n)
            and (marked or header.get("cols") == SWAP_COLUMNS)
            and set(header) == {"session", "seen", "rows", "cols"}, "incomplete swap ring")
    events = []
    for first in range(0, n, 8):
        fields = take("swap_batch")
        require(fields.get("first") == str(first) and set(fields) == {"session", "first", "data"},
                "bad swap batch offset")
        rows = fields["data"].split(";")
        require(len(rows) == min(8, n - first), "wrong swap batch length")
        for row in rows:
            parts = row.split(",")
            require(len(parts) == 4 + marked, "bad swap row")
            events.append(dict(session=fields["session"], serial=parts[0], qpc_ms=parts[1],
                               presented_serial=parts[2], presented_serial_valid=parts[3]))
            if marked:
                events[-1]["at_return"] = parts[4]
    return events


def long_frame_gap(interval_us, native_mfps):
    """Whether an interval spans two native periods. None when the rounding leaves it open: both ends of the interval were rounded
    to 1 us, and the rate to 0.001 fps."""
    # Microseconds times milli-fps give billionths of a native period, so two periods of twice the rate are 4e9.
    if (interval_us - 1) * (2 * native_mfps - 1) >= 4_000_000_000:
        return True
    return False if (interval_us + 1) * (2 * native_mfps + 1) < 4_000_000_000 else None


def long_frame_gaps(intervals, native_mfps):
    spans = [long_frame_gap(gap, native_mfps) for gap in intervals]
    return None if None in spans else sum(spans)


def source_jump_timing(sources, intervals, native_mfps):
    """Group forward skips by their timing, without inferring a cause. The groups are None when the group of a skip is open."""
    require(len(sources) == len(intervals) + 1, "unpaired source and interval")
    across = following = elsewhere = unknown = 0
    undecided = False
    largest = None
    for i, gap in enumerate(intervals):
        before, after = sources[i], sources[i + 1]
        if before < 0 or after < 0:
            unknown += 1
            continue
        skipped = after - before - 1
        if skipped <= 0:
            continue
        # Consecutive long intervals each take priority over the preceding one.
        here = long_frame_gap(gap, native_mfps)
        earlier = long_frame_gap(intervals[i - 1], native_mfps) if i else False
        if here is None or not here and earlier is None:
            undecided = True
        elif here:
            across += skipped
        elif earlier:
            following += skipped
        else:
            elsewhere += skipped
        if largest is None or skipped > largest["skipped"]:
            largest = dict(before_source=before, after_source=after, skipped=skipped,
                           interval_ms=gap / 1000,
                           previous_interval_ms=intervals[i - 1] / 1000 if i else None)
    if undecided:
        across = following = elsewhere = None
    return dict(skipped_across_long_gap=across, skipped_on_next_frame=following,
                skipped_elsewhere=elsewhere, unknown_transitions=unknown, largest_jump=largest)


def swap_trace(events, totals, serials, sources, failed, handed, kinds, compact, clock, native_mfps, floor):
    """The figures of the swaps, and whether the swap record or the row of a frame leaves the side of its one return open."""
    require(totals.get("window_active") == totals.get("telemetry_enabled") == "1",
            "inactive swap telemetry")
    count = len(events)
    require(count >= len(serials) and totals.get("swaps") == str(count)
            and totals.get("frames_presented") == str(len(serials))
            and totals.get("swaps_minus_frames_presented") == str(count - len(serials))
            and totals.get("superseded_before_paint") == "0", "swap totals disagree")
    frames, times, gaps, early = [], [], [], 0
    # Which swaps, and which first swaps of a frame, are dated at their return. An older log does not say it for any swap.
    marks = {event.get("at_return") for event in events}
    require(marks == {None} or marks <= {"0", "1"}, "missing or invalid mark of a swap time")
    returned, frames_returned = [], []
    keys = {"session", "serial", "qpc_ms", "presented_serial", "presented_serial_valid"}
    keys |= (set() if compact else {"utc"}) | (set() if marks == {None} else {"at_return"})
    for i, event in enumerate(events, 1):
        require(event.get("serial") == str(i) and event.get("presented_serial_valid") == "1",
                "missing or invalid swap")
        require(set(event) == keys, "unexpected swap fields")
        returned.append(event.get("at_return") == "1")
        now = thousandths(event.get("qpc_ms", ""))
        if times:
            require(now >= times[-1], "swap clock regressed")
            gaps.append(now - times[-1])
        times.append(now)
        serial = number(event.get("presented_serial", ""))
        if not frames or serial != frames[-1][0]:
            frames.append((serial, now))
            frames_returned.append(returned[-1])
        early += serial < min(floor, serials[0])
    # The app counts the first swap of a serial above all before it as a new frame, also one from before this Play.
    painted = [serial for serial, _ in frames]
    old = sum(serial < min(floor, serials[0]) for serial in painted)
    require(totals.get("new_frame_swaps") == str(len(serials) + old), "swap totals disagree")
    require(painted[old:] == serials and painted[0] > 0
            and all(a < b for a, b in zip(painted, painted[1:])), "swap and request serials disagree")
    open_side = False
    if marks != {None}:
        # The app reads the clock once, right after its own swap returned, and writes that value in the row and here, each rounded on its own.
        own = {}
        for event, now, at_return in zip(events, times, returned):
            if at_return:
                own.setdefault(number(event["presented_serial"]), now)
        for serial, told, at_swap in zip(serials, handed, kinds):
            swap = own.get(serial)
            require(not at_swap or swap is not None and abs(told - swap) <= 1,
                    f"the row of request {serial} says its swap returned at {told / 1000:.3f} ms, "
                    f"the swap record says {'none' if swap is None else f'{swap / 1000:.3f}'}")
            if at_swap and clock is not None:
                open_side = open_side or swap == clock[1] or beside_stop(told, clock[1])
    if not compact:
        # The summary copies its first and last time from these events. A ring carries no such time to compare.
        for key, event in (("first_swap_utc", events[0]), ("last_swap_utc", events[-1])):
            require(totals.get(key) in (None, event.get("utc")), "swap summary and events name different times")
    # The producer rounds both QPC timestamps and the independently computed gap to 0.001 ms.
    maximum = thousandths(totals.get("max_gap_ms", ""))
    before = number(totals.get("max_gap_before_serial", ""))
    require(0 < before < count and totals.get("max_gap_after_serial") == str(before + 1)
            and abs(gaps[before - 1] - maximum) <= 1 and abs(max(gaps) - maximum) <= 1,
            "inconsistent swap gap")
    # The published new-frame maximum also includes the interval to the stop gate.
    intervals = [b[1] - a[1] for a, b in zip(frames, frames[1:])]
    last_to_gate = thousandths(totals.get("tail_gap_ms", ""))
    tail = last_to_gate + times[-1] - frames[-1][1]
    gated = thousandths(totals.get("new_frame_max_gap_ms", ""))
    require(abs(max(intervals + [tail]) - gated) <= 2, "inconsistent new frame gap")
    gated_p95 = thousandths(totals.get("new_frame_p95_gap_ms", ""))
    require(abs(p95(intervals + [tail]) - gated_p95) <= 2, "inconsistent new frame p95")
    span = times[-1] - times[0]
    swap_rate = checked_fps(totals.get("swap_fps", ""), count - 1, span, 1)
    gated_rate = checked_fps(totals.get("new_frame_swap_fps", ""), len(frames),
                             span + last_to_gate, 2)
    extra = {}
    began = times[0]
    reset = began - thousandths(totals.get("head_gap_ms", ""))
    if early:
        # The app's totals are checked. What is reported starts at the first frame of this Play.
        frames, intervals, times, gaps = frames[old:], intervals[old:], times[early:], gaps[early:]
        returned, frames_returned = returned[early:], frames_returned[old:]
        count = len(times)
        extra["repaints_before_first_frame"] = early
    interior = frames[-1][1] - frames[0][1]
    require(interior > 1, "indeterminate new frame span")
    if early:
        maximum, gated, gated_p95 = max(gaps), max(intervals + [tail]), p95(intervals + [tail])
        swap_rate = round((count - 1) * 1_000_000 / (times[-1] - times[0]), 3)
        gated_rate = round(len(frames) * 1_000_000 / (times[-1] + last_to_gate - times[0]), 3)

    def delivered_rate(shown, less, span_us):
        """The rate of the first `shown` frames without the ones whose render failed. None when the log does not say which failed."""
        return None if failed is None else round(max(0, shown - sum(failed[:shown]) - less) * 1_000_000 / span_us, 3)

    if failed is None or any(failed):
        gated_rate = delivered_rate(len(frames), 0, times[-1] + last_to_gate - times[0])
    worst = max(intervals)
    idx = intervals.index(worst)

    def known(figures, dated):
        return figures if all(dated) else dict.fromkeys(figures)

    reasons = []
    if not all(returned):
        reasons.append("the log does not say which swap times were read right after the swap returned" if marks == {None} else
                       f"{returned.count(False)} of {count} swaps are dated after their return, by Qt's signal")
    if clock is not None:
        start, stop, closed = clock
        # The app resets the swap counters just before Play. Three rounded values can disagree by one microsecond.
        require(reset <= start + 1, "swap counters reset after Play started")
        # Same monotonic clock in the render summary and the swap events.
        # Subtracting independently rounded millisecond values can leave
        # one microsecond of disagreement at an exactly coincident gate.
        gate = times[-1] + last_to_gate
        require(start <= began and times[-1] <= closed <= gate + 1,
                "swap events outside Play or stop after summary gate")
        overhead = gate - stop
        # A last frame can still be painted while the app handles the stop. It is no part of the Play window.
        # Both times are printed from the same clock with the same rounding, so only equal ones leave the order open. The row of the
        # frame dates the same return with another rounding, and can leave it open too.
        ordered = [*frames_returned, not open_side and all(now != stop for _, now in frames)]
        if not ordered[-1]:
            reasons.append("a new frame is dated in the microsecond of the stop" if any(now == stop for _, now in frames) else
                           "the row of a new frame dates the return of its swap in the microsecond of the stop or the next one")
        painted = sum(now <= stop for _, now in frames)
        require(painted > 0 and times[0] < stop, "no frame painted before Play stopped")
        play_intervals = intervals[:painted - 1]
        play_tail = stop - frames[painted - 1][1]
        play_gaps = play_intervals + [play_tail]
        longest = max(play_gaps)
        first = play_gaps.index(longest)
        terminal = first == len(play_intervals)
        extra.update(known(dict(source_jump_timing=source_jump_timing(sources[:painted], play_intervals, native_mfps)), ordered))
        # The gate is the last swap's time plus the app's own distance to it, so what that time is does not matter here.
        extra["playback_window"] = dict(play_stop_to_summary_gate_ms=max(0, overhead) / 1000)
        extra["playback_window"].update(known(dict(play_to_first_swap_ms=(times[0] - start) / 1000), returned[:1]))
        extra["playback_window"].update(known(dict(
            last_new_frame_to_play_stop_ms=play_tail / 1000,
            max_gap_ms=longest / 1000, p95_gap_ms=p95(play_gaps) / 1000,
            gaps_at_least_two_native_periods=long_frame_gaps(play_gaps, native_mfps),
            longest_gap=dict(end="play_stop" if terminal else "new_frame",
                             before_request=serials[first], before_source=sources[first],
                             after_request=None if terminal else serials[first + 1],
                             after_source=None if terminal else sources[first + 1],
                             native_periods=round(longest * native_mfps / 1_000_000_000, 3),
                             occurrences=play_gaps.count(longest)),
            frames_per_second=delivered_rate(painted, 0, stop - times[0]),
            painted_after_play_stop=len(frames) - painted), ordered))
    if reasons:
        extra["unknown_swap_times"] = "; ".join(reasons)
    return dict(swaps=count, repaints=count - len(frames),
                **known(dict(max_swap_gap_ms=maximum / 1000, swap_fps=swap_rate), returned),
                **known(dict(
                    new_frame_fps_including_stop=gated_rate,
                    p95_including_stop_ms=gated_p95 / 1000, p95_between_frames_ms=p95(intervals) / 1000,
                    between_frames_fps=delivered_rate(len(frames), 1, interior),
                    last_new_frame_to_gate_ms=tail / 1000,
                    worst_interval_fps_equivalent=round(1_000_000 / worst, 3) if worst else None,
                    max_between_frames_ms=worst / 1000, before_request=serials[idx],
                    after_request=serials[idx + 1], max_including_stop_ms=gated / 1000,
                    before_source=sources[idx], after_source=sources[idx + 1]), frames_returned), **extra), open_side


def check_play_settings(start, summary, first_source, expected):
    frame, fps, drop = expected
    source = number(frame)
    require(thousandths(fps) > 0 and drop in ("0", "1"), "invalid expected Play settings")
    require(start.get("position") == summary.get("start_position") ==
            summary.get("source_start_frame") == summary.get("first_presented_frame") == frame
            and first_source == source, "unexpected initial frame")
    require(summary.get("native_fps") == summary.get("pace_fps") == fps
            and summary.get("fps_override") == "0", "unexpected native pace or override")
    require(start.get("drop_frame") == drop, "unexpected drop mode at Play")
    return dict(start_frame=source, native_fps=fps, drop_frame=drop == "1")


def check_side_records(side, rows, summary):
    """Compare what else the app wrote about this Play with the frame record and the summary, in the fields read here.
    rows holds (serial, display, scale, image width, image height) of every frame. Returns the frames of the catch-up that were made
    after the first count, the slider's travel up to that count, after it, and from the start to the close, each None when the slip
    summary does not say, and the slider's place by count, as far as the frame records say it."""
    indexes, identities, slips, repaid, to_first, after_first, way, heavy = set(), 0, 0, None, None, None, None, {}
    for tag, fields in side:
        if tag == "frame":
            # A HEAVY arm writes one of these for a frame, counted from 1, out of the same values as its row.
            index = number(fields.get("index", ""))
            require(0 < index <= len(rows) and index not in indexes, "frame record out of place")
            indexes.add(index)
            serial, display, scale = rows[index - 1][:3]
            require([fields.get(k) for k in ("serial", "display_frame", "scale_request", "scale_active")]
                    == [str(serial), str(display), "1", str(scale)], "frame record contradicts its row")
            if "position" in fields:
                heavy[index] = number(fields["position"])
        elif tag == "run_identity":
            identities += 1
            require(identities == 1 and fields.get("native_fps") == summary.get("native_fps")
                    and fields.get("render_size_last") in ("na", "%dx%d" % rows[-1][3:]),
                    "run identity contradicts the summary or the rows")
        elif tag == "slip_summary":
            slips += 1
            require(slips == 1, "two slip summaries")
            if "startup_catchup_after_first" in fields:
                repaid = number(fields["startup_catchup_after_first"])
            if "timeline_delta_at_first_present" in fields:
                to_first = number(fields["timeline_delta_at_first_present"])
            if "timeline_frames_after_first" in fields:
                after_first = number(fields["timeline_frames_after_first"])
            if "timeline_advance_by_path" in fields:
                parts = ADVANCE.fullmatch(fields["timeline_advance_by_path"])
                require(parts, "invalid timeline_advance_by_path")
                way = sum(map(int, parts.groups()))
        else:
            # Both recon summaries, CPU and GPU, count a frame as reduced only at a scale above 1.
            require(fields.get("reduced_recon_frames") == "0",
                    "a reduced reconstruction contradicts full-resolution playback")
    return repaid, to_first, after_first, way, heavy


def audit(raw, *, sha256, nonce, width, height, pipeline, engine_mode, pace, presenter,
          require_swap_trace=False, require_stop_clock=False, require_cpu_observations=False,
          expect_play=None):
    require(0 < len(raw) <= LIMIT and b"\0" not in raw, "empty, oversized or binary log")
    require(hashlib.sha256(raw).hexdigest() == sha256.lower(), "log digest mismatch")
    require(re.fullmatch("[0-9a-fA-F]{32}", nonce), "invalid launcher nonce")
    require(pipeline in ("cpu", "gpu_texture_no_readback") and min(width, height) > 0
            and engine_mode >= 0, "invalid comparison settings")
    require(presenter in EXPECTED and (pipeline == "cpu") == (presenter == "none"),
            "incompatible presenter and pipeline")
    side, places = [], Places()
    stream = records(raw, VERBOSE if require_swap_trace else MARKER, side, places)

    def take(tag):
        name, values = next(stream, (None, {}))
        require(name == tag, "missing or misplaced " + tag)
        return values

    start = take("start")
    events = []
    tag, summary = next(stream, (None, {}))
    while tag == "gpu_window.swap":
        events.append(summary)
        tag, summary = next(stream, (None, {}))
    require(tag == "summary", "missing or misplaced summary")
    require(pace in ("paced", "unpaced"), "invalid pacing")
    if pace == "unpaced":
        unpaced = take("pace_unpaced")
        require(unpaced.get("active") == "1" and unpaced.get("drop_frame") == start.get("drop_frame") == "0", "unpaced binding")
        check_nonce(unpaced, "pace_unpaced", nonce, "unpaced binding")
    timing_summary = take("pace_summary")
    gpu = take("gpu_summary")
    header = take("handoffs")
    require(summary.get("reason") in ("play-stop", "visual-capture"), "abnormal stop")
    check_nonce(summary, "summary", nonce, "wrong run")
    require(start.get("position") == summary.get("start_position"), "start and summary disagree on the first position")
    require(start.get("frame_telemetry") == summary.get("frame_telemetry") == "1" and start.get("scale_request") == "1"
            and all(summary.get(k) == "1" for k in
                    ("scale_request_start", "scale_request_last", "scale_active_last"))
            and summary.get("gpu_texture_route_scale_clamp_active") == "0"
            # The app writes 0 here whenever the clamp is off.
            and summary.get("gpu_texture_route_scale_clamp_requested_scale", "0") == "0", "scale or telemetry")
    require(all(summary.get(k) == "0" for k in
                ("wrapped", "wrap_count", "jump_to_first_count", "restart_count")), "loop or restart")
    floor = number(start.get("start_serial", ""))
    require(summary.get("start_serial") == start["start_serial"], "inconsistent serial floor")
    low = number(start.get("cut_in", "")) - 1
    high = number(start.get("cut_out", "")) - 1
    require(0 <= low <= high < number(summary.get("total_frames", "")), "invalid cut")
    require("native_fps" in summary, "the log does not say the native rate")
    n = number(summary.get("presented_frames", ""), 4096)
    require(n >= 2 and str(n) == header.get("rows") == header.get("seen"), "missing or capped rows")
    require(header.get("cols") in (COLUMNS, CPU_COLUMNS, TIMED_COLUMNS, KIND_COLUMNS, RENDER_COLUMNS), "unknown columns")
    observed, timed = header["cols"] != COLUMNS, header["cols"] in (TIMED_COLUMNS, KIND_COLUMNS, RENDER_COLUMNS)
    failed = [] if header["cols"] == RENDER_COLUMNS else None
    cpu = collections.Counter()
    expected_cpu = {0: "bilinear", 1: "amaze"}.get(engine_mode)
    if require_cpu_observations:
        require(observed and pipeline == "cpu" and expected_cpu, "missing CPU evidence or wrong route")
    required = {"session", "rows", "seen", "cols"}
    clock, handed, kinds = None, [], []
    # Where the toolbar Stop seeks to is the cut-in of that moment. The start line holds the one of the Play start.
    # One moved and moved back stands where it stood, so the app also says whether it moved.
    moved = header.get("cut_in_moved")
    require(moved in (None, "0", "1"), "invalid cut-in flag")
    closed_cut_in = number(header.get("closed_cut_in", "0"))
    cut_in, cut_in_unknown = None, "cut-in moved during Play"
    if "closed_cut_in" not in header:
        cut_in_unknown = "the log does not say where cut-in stood at the close"
    elif moved is None:
        cut_in_unknown = "the log does not say whether cut-in moved during Play"
    elif closed_cut_in == low + 1 and moved == "0":
        cut_in = low
    if set(header) - {"closed_cut_in", "cut_in_moved"} == required | {"start_qpc_ms", "stop_qpc_ms", "closed_qpc_ms"}:
        clock = tuple(thousandths(header[key]) for key in ("start_qpc_ms", "stop_qpc_ms", "closed_qpc_ms"))
        require(clock[0] < clock[1] <= clock[2] and
                abs(clock[2] - clock[0] - thousandths(summary.get("elapsed_ms", ""))) <= 1,
                "inconsistent Play clock")
    else:
        require(set(header) == required and not timed and not require_stop_clock, "missing clock or unexpected header")
    # Window captures close the session while Play goes on, so such a record has no stop before its close.
    require(clock is None or summary["reason"] != "visual-capture" or clock[1] == clock[2],
            "a session that closed for window captures has no Play stop")
    unreadable, unplaced, unknown_clip = places.unreadable()
    maybe_shown = []
    counts = collections.Counter()
    presenters = collections.Counter()
    issues =collections.Counter()
    first = {}
    last_serial = 0
    previous = None
    jumps = repeats = backwards = 0
    index = 0
    displays = []
    requests = []
    serials = []
    sources = []
    shown = []
    while index < n:
        fields = take("handoff_batch")
        require(fields.get("first") == str(index)
                and set(fields) == {"session", "first", "data"}, "unexpected record or offset")
        rows = fields["data"].split(";")
        require(len(rows) == min(8, n - index), "missing or extra rows")
        for row in rows:
            parts = row.split(",")
            require(len(parts) == header["cols"].count(",") + 1, "row shape")
            if failed is not None:
                failed.append(number(parts.pop(), 1) == 1)
            if header["cols"] in (KIND_COLUMNS, RENDER_COLUMNS):
                kinds.append(number(parts.pop(), 1))
            if timed:
                handed.append(number(parts.pop()))
            if observed:
                observation = CPU_OBSERVATIONS[number(parts.pop(), len(CPU_OBSERVATIONS) - 1)]
                cpu[observation] += 1
            # Only the selected input and engine setting can use -1 for unknown.
            serial, display, request, source, w, h, tw, th, scale, route, mode, selected = (
                -1 if i in (3, 10) and token == "-1" else number(token)
                for i, token in enumerate(parts))
            require(route < len(PIPELINES), "unknown pipeline")
            require(selected < len(PRESENTERS), "invalid presenter")
            counts[PIPELINES[route]] += 1
            presenters[PRESENTERS[selected]] += 1
            displays.append(display)
            requests.append(request)
            serials.append(serial)
            sources.append(source)
            shown.append((serial, display, scale, w, h))
            if index == 0:
                require(str(display) == summary.get("first_presented_frame"), "first display mismatch")
            if index == n - 1:
                require(str(display) == summary.get("last_presented_frame"), "last display mismatch")
            checks = {
                "stale_serial": serial < floor or serial <= last_serial,
                "display_request": display != request,
                "outside_cut": not low <= request <= high or not low <= display <= high,
                "missing_source": source == -1,
                "substituted": source >= 0 and source != request,
                "image_size": (w, h) != (width, height),
                "texture_size": route == 4 and (tw, th) != (width, height),
                "scale": scale != 1,
                "pipeline": PIPELINES[route] != pipeline,
                "engine_setting": mode != engine_mode,
                "presenter": selected not in EXPECTED[presenter] or (route == 4) != (selected != 0),
                "render_failed": failed is not None and failed[-1],
                # The app draws such a frame only when no other can stand in, and does not count that as a failed render.
                "known_unreadable": source in unreadable and not (failed and failed[-1]),
            }
            if not (failed and failed[-1]):
                maybe_shown.append(source)
            if observed and pipeline == "cpu":
                checks["cpu_observation"] = observation == "ambiguous" or (
                    observation in ("bilinear", "amaze") and observation != expected_cpu)
                if require_cpu_observations:
                    checks["cpu_missing"] = observation == "unobserved"
            for name, bad in checks.items():
                if bad:
                    first.setdefault(name, index)
                    issues[name] += 1
            if previous is not None and source >= 0:
                jumps += max(0, source - previous - 1)
                repeats += source == previous
                backwards += source < previous
            previous = source if source >= 0 else None
            last_serial = max(last_serial, serial)
            index += 1
    require(index == n, "incomplete trace")
    unknown_status = "the log does not say whether the render of a frame failed" if failed is None else None
    if failed and issues["known_unreadable"]:
        # Two records of one frame disagree, so what was delivered is unknown.
        unknown_status = f"the app called frame {sources[first['known_unreadable']]} unreadable, and its row says that its render did not fail"
        failed = None
    elif failed is not None and unplaced.intersection(maybe_shown):
        # Of this clip or of another one: no finding against the frame, and no rate that counts it as delivered.
        unknown_status = (f"the app called frame {next(source for source in maybe_shown if source in unplaced)} unreadable, and that report "
                          "cannot be placed: the log does not say of which clip")
        failed = None
    require(not timed or clock[0] <= handed[0] + 1 and handed[-1] <= clock[2] + 1
            and all(a <= b for a, b in zip(handed, handed[1:])), "impossible hand-over times")
    if require_cpu_observations:
        require(cpu[expected_cpu] > 0, "no matching fresh CPU debayer")
    if observed:
        require(sum(cpu.values()) == n, "incomplete CPU observation count")
    # For unpaced legs each recorded display index must agree with the
    # corresponding timing row. The slider position can lead the display.
    tag, trace = next(stream, (None, None))
    times, positions = [], []
    timing_checked = tag == "present_trace_header"
    if pace == "unpaced" or timing_checked:
        require(tag == "present_trace_header" and trace.get("rows") == str(n), "missing timing trace")
        require(trace.get("cols") == TRACE_COLUMNS, "unknown timing columns")
        for i, display in enumerate(displays):
            row = take("present_trace").get("row", "")
            require(TRACE_ROW.fullmatch(row), "incomplete or invalid timing row")
            tokens = row.split(",")
            require(tokens[:2] == [str(i), str(display)], "timing trace and handoffs disagree")
            positions.append(number(tokens[2]))
            times.append(thousandths(tokens[3]))
        # Row times and the summary come from the same clock reads, each rounded on its own.
        require(abs(times[0] - thousandths(summary.get("first_present_ms", ""))) <= 1
                and all(a < b for a, b in zip(times, times[1:]))
                and times[-1] <= thousandths(summary.get("elapsed_ms", "")) + 1, "impossible times in the timing trace")
        # A frame is counted after its hand-over.
        require(all(t - clock[0] <= counted + 1 for t, counted in zip(handed, times)), "a frame counted before its hand-over")
        tag, trace = next(stream, (None, None))
    extra, swap_beside_stop = {}, False
    if expect_play is not None:
        extra["play_settings"] = check_play_settings(start, summary, sources[0], expect_play)
    if require_swap_trace:
        compact = tag == "swap_ring"
        if compact:
            require(not events, "mixed swap sources")
            events = ring_events(trace, take)
            tag, trace = next(stream, (None, None))
        extra["trace_source"] = "post_stop_ring" if compact else "verbose"
        require(pipeline == "gpu_texture_no_readback" and tag == "gpu_window_swaps", "missing GPU swap trace")
        extra["window_swap_trace"], swap_beside_stop = swap_trace(
            events, trace, serials, sources, failed, handed, kinds, compact, clock, thousandths(summary["native_fps"]), floor)
        tag, trace = next(stream, (None, None))
    require(tag is None, "extra evidence")
    repaid, to_first, after_first, way, heavy = check_side_records(side, shown, summary)
    # The slider's travel up to the first count, wherever the app writes it besides the catch-up.
    others = {} if to_first is None else {"timeline_delta_at_first_present": to_first}
    if "start_position" in summary:
        for name, place in (("the timing trace", positions[0] if positions else None), ("the frame record", heavy.get(1))):
            if place is not None:
                others[name] = place - number(summary["start_position"])
    twice = two_values(summary, timing_summary, places, heavy, positions, after_first, way)
    # Every place that a record names. The lowest one tells whether the slider was ever before the start.
    named = [*((f"the display number of row {i}", place) for i, place in enumerate(displays, 1)),
             *((f"the request of row {i}", place) for i, place in enumerate(requests, 1)),
             *((f"the timing trace at count {i}", place) for i, place in enumerate(positions, 1)),
             *((f"the frame record of count {i}", place) for i, place in heavy.items()), *places.seen]
    extra["presentation_window"] = presentation_window(summary, timing_summary, n, clock, handed, kinds, failed, cut_in, cut_in_unknown,
                                                       repaid, others, twice, min(named, key=lambda item: item[1]), swap_beside_stop)
    for label in PIPELINES:
        require(counts[label] == number(gpu.get(label + "_frames", ""), n), "pipeline totals disagree")
    if unknown_status:
        extra["unknown_render_status"] = unknown_status
    if unknown_clip.intersection(maybe_shown):
        extra["unplaced_unreadable_frames"] = sorted(unknown_clip.intersection(maybe_shown))
    # One name only when every row carries it. A cached, ambiguous or unobserved row among fresh kernels makes it mixed.
    cpu_run = (next(iter(cpu)) if len(cpu) == 1 else "mixed") if observed and pipeline == "cpu" else None
    return dict(cpu_run=cpu_run, cpu_observations=dict(cpu), rows=n, pace=pace, timing_ids_checked=timing_checked, pipeline_counts=dict(counts), issue_counts=dict(issues),
                presenter_counts=dict(presenters), first_issue_index=first,
                render_failed_frames=None if failed is None else [display for display, bad in zip(displays, failed) if bad], skipped_input_indices=jumps,
                repeated_inputs=repeats, backwards_inputs=backwards,
                kernel_execution="unverified", image_buffers="unverified", display_swaps="unverified", **extra)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--require-swap-trace", action="store_true")
    parser.add_argument("--require-stop-clock", action="store_true")
    parser.add_argument("--require-cpu-observations", action="store_true")
    parser.add_argument("--expect-play", nargs=3, metavar=("START", "NATIVE_FPS", "DROP_FRAME"),
                        help="check initial source, native rate and drop mode, e.g. 0 23.976 1")
    for key in ("sha256", "nonce"):
        parser.add_argument("--" + key, required=True)
    for key in ("width", "height", "engine-mode"):
        parser.add_argument("--" + key, type=int, required=True)
    parser.add_argument("--pace", choices=("paced", "unpaced"), required=True)
    parser.add_argument("--presenter", choices=tuple(EXPECTED), required=True)
    parser.add_argument("--pipeline", choices=("cpu", "gpu_texture_no_readback"), required=True)
    args = vars(parser.parse_args())
    path = args.pop("log")
    try:
        require(path.is_file(), "expected a regular file")
        with path.open("rb") as handle:
            result = audit(handle.read(LIMIT + 1), **args)
    except (ValueError, OSError) as error:
        parser.error(str(error))
    print(json.dumps(result, sort_keys=True))
    return int(bool(result["issue_counts"] or result["backwards_inputs"] or result["repeated_inputs"]
                    or result["skipped_input_indices"]))


if __name__ == "__main__":
    raise SystemExit(main())
