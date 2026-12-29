#!/usr/bin/env python3
"""Compare the Look Assist analysis of two smoke-run.log files, field by field.

LOOK-ASSIST-CLIP-OPEN-GUI-BLOCK-1: the analysis moved its heavy calls off the GUI thread and has to land on the
same look. A control arm and a treatment arm of one clip and one backend must report the same analysis.

Compared, in log order (a daylight fallback re-runs the apply, so an event can appear more than once):
    look_assist.apply.result, look_assist.apply.auto_wb, look_assist.apply.color_balance,
    look_assist.apply.post_balance, look_assist.window_lit_interior, look_assist.display_meter,
    and the LOOK_STATE_FIELDS of gui_smoke.visual_state.

Excluded, and why:
    - the timestamp and thread id: they are the line's prefix, not a field, and differ on every run.
    - last_serial, next_serial (apply.result): render-request counters. Waiting for a running render before the
      analysis moves them, and neither is an input of the look.
    - every other visual_state field: GPU route, scope and window state, not the look.

--require-dynamic reads release build logs, whose lines end with the record. It takes nothing off a line: text behind a
record that it reads, such as the source place that a debug build writes there, is refused or is a difference.

Exit 0 identical, 1 differs or a requirement failed, 2 usage or an unreadable log. A check that finds nothing to
compare fails: an arm with no analysis, or with Look Assist off, can never read as identical.
"""
import argparse
import hashlib
import json
import math
import re
import sys
from datetime import datetime

COMPARED_EVENTS = (
    "look_assist.apply.result",
    "look_assist.apply.auto_wb",
    "look_assist.apply.color_balance",
    "look_assist.apply.post_balance",
    "look_assist.window_lit_interior",
    "look_assist.display_meter",
)
VISUAL_STATE_EVENT = "gui_smoke.visual_state"
LOOK_STATE_FIELDS = (
    "look_assist_enabled",
    "look_assist_diagnostics_valid",
    "look_assist_scene",
    "exposure",
    "contrast",
    "pivot",
    "shadows",
    "highlights",
    "vibrance",
    "temperature",
    "tint",
    "raw_black",
    "raw_white",
    "chroma_smooth",
    "look_assist_flavor",
)
EXCLUDED_FIELDS = frozenset(("last_serial", "next_serial"))
ANALYSIS_START_EVENTS = ("look_assist.toggle.frame_ready_apply", "look_assist.setSliders.frame_ready_apply")
REQUIRED_RESULT_FIELDS = ("analysis", "scene", "final_temp", "final_tint")

_STAMP_RX = re.compile(r"^\[([^\]]+)\]\s+\[[^\]]+\]\s+\[[^\]]+\]")
_LINE_RX = re.compile(
    r"^\[(?P<stamp>[^\]]+)\]\s+\[[^\]]+\]\s+\[[^\]]+\]\s+interaction_trace\s+event=(?P<event>\S+)\s*(?P<body>.*)$"
)
_FIELD_RX = re.compile(r"(?<!\S)(?P<key>[A-Za-z_][A-Za-z0-9_]*)=(?P<value>\S*)")


DYNAMIC_INPUT_FIELDS = (
    "raw_black", "raw_white", "chroma_smooth", "dual_iso_mode", "dual_iso_interp",
    "dual_iso_alias_map", "dual_iso_fullres", "scale_request", "quality_mode", "receipt_supplied",
)
_INPUT_CHOICES = {
    "chroma_smooth": range(4), "dual_iso_mode": range(3), "dual_iso_interp": (0, 1),
    "dual_iso_alias_map": (0, 1), "dual_iso_fullres": (0, 1), "receipt_supplied": (0, 1),
    "scale_request": (1, 2, 4, 8), "quality_mode": range(5),
    # RAW sliders cover at most 16 bits. The black slider stores tenths.
    "raw_black": range(655351), "raw_white": range(65536),
}
_PLAY_RUNTIME = ("play_raw", "play_iso", "play_interp", "play_alias",
                 "play_fullres", "play_force_mean", "play_disable_alias", "play_scale")
# The RAW controls on screen at Play, and the field of both the completion and the visual state row that must hold the same value.
_PLAY_CONTROLS = {"play_raw_black": "raw_black", "play_raw_white": "raw_white", "play_chroma": "chroma_smooth"}
_PLAY_EVENTS = ("play.toggled.begin", "play.toggled.end", "play.triggered.begin", "play.triggered.end")
# A Play that has begun and has not ended starting. Nothing may take the grade away from under it.
_PLAY_STARTING = ("starting", "toggled", "triggering")
_DYNAMIC_EVENTS = ("look_assist.dynamic.sample_rejected", "look_assist.dynamic.sample_start", "look_assist.dynamic.sample_complete",
                   "look_assist.dynamic.sampler", "look_assist.dynamic.toggle", "look_assist.toggle.begin", "look_assist.toggle.end",
                   "frame_refresh.request") + _PLAY_EVENTS
# The rows read by some of their fields, or by the event alone. The player writes each with a fixed list of names and no other text.
# sample_start is not here: dynamic_replay knows its whole list.
_NAMED_EVENTS = tuple(event for event in _DYNAMIC_EVENTS if event != "look_assist.dynamic.sample_start") + ANALYSIS_START_EVENTS + (
    "look_assist.setSliders.begin", "look_assist.setSliders.end", "look_assist.apply.timing", "gui_smoke.look_assist_settle")
# Where the time of a sampler child went, at the end of the player's sampler record. A player from before them writes none of them.
_SAMPLER_TIMES = ("launch_ms", "first_sample_ms", "last_sample_ms", "samples", "child_cpu_ms", "child_read_mb")
_SAMPLER_FIELDS = ("mode", "fallback", "elapsed_ms", "curve_sha256") + _SAMPLER_TIMES
_MAX_SAMPLES = 48                 # LookAssistDynamicConfig::maxKeyframes, which GUI jobs leave at its default
# The writer divides a signed 64-bit count of 100 ns, and an unsigned one of bytes.
_MAX_CHILD_CPU_MS = (2**63 - 1) // 10000
_MAX_CHILD_READ_MB = (2**64 - 1) // 1000000
_FIRST_SAMPLE_MS, _NO_PROGRESS_MS = 120000, 60000     # DynamicLookAssistProcessOptions, which the player leaves at their defaults
_MAX_PROCESSORS = 2048            # the most logical processors that one Windows can have
_MAX_READ_MB_PER_MS = 10000       # ten terabytes in a second, more than the memory of any machine gives
_SLIDER_LIMITS = {"exp": (-400, 400), "temp": (2000, 10000), "tint": (-100, 100)}
_MAX_EXPOSURE_EXCURSION = 200     # LookAssistDynamicConfig::maxExposureExcursion, which GUI jobs leave at its default
_CURVE_KEY_RX = re.compile(r"(0|[1-9][0-9]{0,9})" + r":(0|-?[1-9][0-9]{0,9})" * 3)


def _curve_keys(text, first, last):
    """The (frame, exp, temp, tint) keys of one written curve, or None when the player cannot have written it.

    Mirrors LookAssistKeyframeCurve::parse, and holds every key inside the cut that was sampled.
    """
    keys = []
    for entry in (text or "").split(";"):
        match = _CURVE_KEY_RX.fullmatch(entry)
        if not match:
            return None
        key = tuple(int(value) for value in match.groups())
        if not (keys[-1][0] + 1 if keys else first) <= key[0] <= last:
            return None
        if any(not low <= value <= high for value, (low, high) in zip(key[1:], _SLIDER_LIMITS.values())):
            return None
        keys.append(key)
    return keys


def _fits_cut(keys, first, last, anchor, anchor_exposure):
    """Mirrors measuredCurveFitsCut: a complete measurement is its anchor alone, or reaches both ends of the cut.

    And what buildLookAssistKeyframeCurve gives: the one key is the anchor with its own exposure, and keys that all hold the
    same values became that one key. No key leaves the exposure bound around the anchor (lookAssistCurveWithinExcursion).
    The white balance of the anchor stays unchecked: its clip bounds are not in the log.
    """
    if len(keys) == 1:
        return keys[0][:2] == (anchor, anchor_exposure)
    if any(abs(key[1] - anchor_exposure) > _MAX_EXPOSURE_EXCURSION for key in keys):
        return False
    return keys[0][0] == first and keys[-1][0] == last and len({key[1:] for key in keys}) > 1


def _schedule_has(span, samples, frames=()):
    """Mirrors lookAssistDynamicSampleFrames: some step gives a cut of span + 1 frames this many samples, `frames` among them.

    Every frame counts from the start of the cut. The step is not in the log, because it follows from the frame rate of the clip.
    """
    inner = [frame for frame in frames if 0 < frame < span]
    if not 2 <= samples <= min(_MAX_SAMPLES, span + 1):
        return False
    # start, start + step, ... and the end: the steps from `low` to `high` give this number of samples.
    low = -(-span // (samples - 1))
    high = -(-span // (samples - 2)) - 1 if samples > 2 else span
    if low <= high:
        whole = math.gcd(*inner)      # a step that meets every inner frame divides this, and fits into it at most samples - 1 times
        if not inner or any(whole % times == 0 and low <= whole // times <= high for times in range(1, samples)):
            return True
    # A step that would give more samples than the cap: the cap spread evenly over the cut, each to the nearest frame (never a tie).
    if samples != _MAX_SAMPLES or span < _MAX_SAMPLES:
        return False
    gaps = _MAX_SAMPLES - 1
    return set(inner) <= {(2 * at * span + gaps) // (2 * gaps) for at in range(_MAX_SAMPLES)}


def _child_can_have(launched, first, last, elapsed, samples, cpu, read):
    """Whether one child can have these times and these two numbers of its job object, which are read together or not at all."""
    # DynamicLookAssistProcessOptions: a sample that is first seen after that much silence is not taken.
    if not (0 <= launched <= first <= last <= elapsed
            and first - launched <= _FIRST_SAMPLE_MS and last - first <= _NO_PROGRESS_MS * (samples - 1)):
        return False
    if cpu == -1 or read == -1:
        return cpu == read
    # Windows counts processor time in ticks of at most 16 ms, for each processor.
    return (cpu <= min(_MAX_CHILD_CPU_MS, (elapsed + 16) * _MAX_PROCESSORS)
            and read <= min(_MAX_CHILD_READ_MB, (elapsed + 16) * _MAX_READ_MB_PER_MS))


def _curve_sha256(text):
    """The player's digest of a written curve: the text itself, which _curve_keys has found canonical."""
    return hashlib.sha256(text.encode("ascii")).hexdigest()


def _trimmed(keys, trim):
    """Mirrors LookAssistKeyframeCurve::applyManualOffset: each slider stops at its end."""
    return [key[:1] + tuple(min(high, max(low, value + offset))
                            for value, offset, (low, high) in zip(key[1:], trim, _SLIDER_LIMITS.values()))
            for key in keys]


def _unread_parts(body):
    """The parts of a record that _FIELD_RX takes for no field, each in quotes, so that none can be taken for a name.

    The player puts a plain space between two fields. Any other blank is text.
    """
    return [ascii(part) for part in body.removesuffix("\r").split(" ") if part and not _FIELD_RX.fullmatch(part)]


def _names_by_event(text):
    """The names, and the parts that are no field, of the rows whose values are not all compared: {event: {name: its first line}}."""
    found = {}
    for number, line in enumerate(text.split("\n"), 1):
        match = _LINE_RX.match(line)
        if not match or match["event"] not in _NAMED_EVENTS + (VISUAL_STATE_EVENT,):
            continue
        body = match["body"]
        if match["event"] == VISUAL_STATE_EVENT:
            # The GPU texts before its last field hold spaces and belong to the route. Nothing stands behind that field.
            body = re.split(r"(?<!\S)look_assist_flavor=\S*", body, maxsplit=1)[-1]
        names = found.setdefault(match["event"], {})
        for name in [field["key"] for field in _FIELD_RX.finditer(body)] + _unread_parts(body):
            names.setdefault(name, number)
    return found


def _name_differences(control_text, treatment_text):
    """What stands in the rows of one arm only. Which rows there are, and how many, can differ between healthy arms.

    So can the times of the sampler child: one arm can be a player from before them. dynamic_replay wants all of them or none.
    """
    arms = {"control": _names_by_event(control_text), "treatment": _names_by_event(treatment_text)}
    return [f"{event}: {name} at line {number} is in the {arm} only"
            for arm, other in (("control", "treatment"), ("treatment", "control"))
            for event, names in arms[arm].items() if event in arms[other]
            for name, number in names.items() if name not in arms[other][event]
            and not (event == "look_assist.dynamic.sampler" and name in _SAMPLER_TIMES)]


def parse_log(text, *, strict_inputs=False):
    """Keep trace fields and clock-only rows from the same timestamped log."""
    rows = []
    for number, line in enumerate(text.split("\n"), 1):
        match = _LINE_RX.match(line)
        if not match:
            stamp = _STAMP_RX.match(line)
            if stamp:
                rows.append((number, stamp.group(1), "", {}))
            continue
        fields = {}
        seen = set()
        event, body = match.group("event"), match.group("body")
        pairs = _FIELD_RX.findall(body)
        if event in ("look_assist.dynamic.sample_start", "look_assist.dynamic.sampler"):
            pairs += [(part, "") for part in _unread_parts(body)]       # dynamic_replay refuses each name that it does not know
        for key, value in pairs:
            # A duplicate, in whatever case it is spelled, cannot establish which RAW setting was applied.
            name = key.casefold()
            if strict_inputs and name in seen:
                if (event in _DYNAMIC_EVENTS + _NAMED_EVENTS + COMPARED_EVENTS
                        or (event == VISUAL_STATE_EVENT and name in DYNAMIC_INPUT_FIELDS + LOOK_STATE_FIELDS)):
                    value = None
            seen.add(name)
            fields[key] = value
        if strict_inputs and event in COMPARED_EVENTS and _unread_parts(body):
            fields["(other text)"] = " ".join(_unread_parts(body))      # compared like a field: arms that differ there are not identical
        rows.append((number, match.group("stamp"), event, fields))
    return rows


def _compared_rows(rows):
    out = {}
    for _number, _stamp, event, fields in rows:
        if event in COMPARED_EVENTS:
            out.setdefault(event, []).append({k: v for k, v in fields.items() if k not in EXCLUDED_FIELDS})
        elif event == VISUAL_STATE_EVENT:
            out.setdefault(event, []).append({k: fields.get(k) for k in LOOK_STATE_FIELDS})
    return out


def _event_order(rows):
    return [event for _number, _stamp, event, _fields in rows if event in COMPARED_EVENTS or event == VISUAL_STATE_EVENT]


def compare_rows(control_rows, treatment_rows):
    """Returns the list of differences, one string each."""
    control = _compared_rows(control_rows)
    treatment = _compared_rows(treatment_rows)
    differences = []
    control_order = _event_order(control_rows)
    treatment_order = _event_order(treatment_rows)
    if control_order != treatment_order:
        differences.append("event order: control=%s treatment=%s" % (",".join(control_order), ",".join(treatment_order)))
    for event in COMPARED_EVENTS + (VISUAL_STATE_EVENT,):
        left = control.get(event, [])
        right = treatment.get(event, [])
        if len(left) != len(right):
            differences.append("%s: %d line(s) in control, %d in treatment" % (event, len(left), len(right)))
        for index, (a, b) in enumerate(zip(left, right)):
            for key in sorted(set(a) | set(b)):
                if a.get(key) != b.get(key):
                    differences.append("%s[%d].%s: control=%s treatment=%s" % (event, index, key, a.get(key), b.get(key)))
    return differences


def _last_result(rows):
    results = [fields for _n, _s, event, fields in rows if event == "look_assist.apply.result"]
    return results[-1] if results else None


def requirement_failures(rows, arm, require_walk=False, require_surface_search=False):
    """What one arm must show for the comparison to mean anything."""
    failures = []
    result = _last_result(rows)
    if result is None:
        failures.append("%s: no look_assist.apply.result line" % arm)
    for fields in (fields for _n, _s, event, fields in rows if event == "look_assist.apply.result"):
        for key in REQUIRED_RESULT_FIELDS:
            if not fields.get(key):
                failures.append("%s: look_assist.apply.result has no %s" % (arm, key))
    states = [fields for _n, _s, event, fields in rows if event == VISUAL_STATE_EVENT]
    if not states:
        failures.append("%s: no %s line" % (arm, VISUAL_STATE_EVENT))
    for fields in states:
        if fields.get("look_assist_enabled") != "1":
            failures.append("%s: look_assist_enabled=%s (Look Assist must be on in every leg)" % (arm, fields.get("look_assist_enabled")))
        if fields.get("look_assist_diagnostics_valid") != "1":
            failures.append("%s: look_assist_diagnostics_valid=%s, the analysis did not land" % (arm, fields.get("look_assist_diagnostics_valid")))
        for key in LOOK_STATE_FIELDS:
            if not fields.get(key):
                failures.append("%s: %s has no %s" % (arm, VISUAL_STATE_EVENT, key))
    # Each start needs its own result, in log order: a result before a start, or one shared with a later start, does not
    # finish it. A count over the whole log let an earlier surplus result hide a final analysis that never wrote one.
    open_start = None
    for number, _s, event, _f in rows:
        if event in ANALYSIS_START_EVENTS:
            if open_start is not None:
                failures.append("%s: the analysis started at line %d wrote no result before the next one started at line %d"
                                % (arm, open_start, number))
            open_start = number
        elif event == "look_assist.apply.result":
            open_start = None
    if open_start is not None:
        failures.append("%s: the analysis started at line %d wrote no result" % (arm, open_start))
    # Every analysis in the log, not only the last: an earlier one that skipped the walk is what the requirement is for.
    for fields in (fields for _n, _s, event, fields in rows if event == "look_assist.apply.result"):
        if require_walk and fields.get("post_walk_ran") != "1":
            failures.append("%s: post_walk_ran=%s, this arm cannot catch a skipped refinement" % (arm, fields.get("post_walk_ran")))
        if require_surface_search and fields.get("surface_search") != "converged":
            failures.append("%s: surface_search=%s, this arm does not cover the window-lit route" % (arm, fields.get("surface_search")))
    return failures


def play_after_landing_failure(rows, arm):
    """Every Play in a log must come after the latest analysis landed, or a played frame showed the baseline look.

    Every Play, not only the first: a later analysis (a clip load, a toggle) that a Play overtakes shows the same defect.
    The toggle route lands at look_assist.toggle.end, not at its result line: the receipt sync and the refresh come after
    that line. The clip-load route has no such line, and its result line is the last thing the analysis writes.
    Returns the first failing Play, or None.
    """
    landed = False
    toggle_open = False
    result_seen = False
    for number, _stamp, event, fields in rows:
        if event == "look_assist.toggle.frame_ready_apply":
            toggle_open = True
            landed = False
            result_seen = False
        elif event == "look_assist.setSliders.frame_ready_apply":
            landed = False
            result_seen = False
        elif event == "look_assist.toggle.end" and fields.get("checked") == "1":
            toggle_open = False
            landed = result_seen
        elif event == "look_assist.apply.result":
            result_seen = True
            if not toggle_open:
                landed = True
        if event == "play.toggled.begin" and fields.get("checked") == "1" and not landed:
            return "%s: play.toggled at line %d comes before the analysis landed" % (arm, number)
    return None


def _stamp_ms(stamp):
    return datetime.strptime(stamp.replace("Z", "+0000"), "%Y-%m-%dT%H:%M:%S.%f%z").timestamp() * 1000.0


def _int_or_none(text):
    try:
        return int(text)
    except (TypeError, ValueError):
        return None


def _gap_ms(start, end):
    try:
        # Event order is still valid if the machine clock steps backwards.
        delta = _stamp_ms(end) - _stamp_ms(start)
        return round(delta, 1) if delta >= 0 else None
    except (ValueError, OverflowError, OSError):
        return None


def _runtime_matches_selection(selected, runtime):
    """Mirror DualIsoPlaybackPolicy for the selected settings of this Play."""
    if not selected or selected["dual_iso_mode"] != runtime["play_iso"]:
        return False
    # gui_smoke.visual_state also reports the resolved scale. A different
    # scale at Play cannot establish replay of that fixed selection.
    scale = runtime["play_scale"]
    if selected["scale_request"] != scale:
        return False
    if runtime["play_disable_alias"] == "1" and scale not in ("4", "8"):
        return False
    mode = runtime["play_iso"]
    if mode != "1" or runtime["play_raw"] == "0":
        if runtime["play_force_mean"] != "0" or runtime["play_disable_alias"] != "0":
            return False
    actual = runtime["play_interp"], runtime["play_alias"], runtime["play_fullres"]
    if mode == "2":  # Explicit preview overrides all three controls.
        return actual == ("1", "0", "0")
    authored = selected["dual_iso_interp"], selected["dual_iso_alias_map"], selected["dual_iso_fullres"]
    # DualIsoPlaybackPolicy suppresses automatic alias relaxation at x2.
    return actual == authored or (mode == "1" and scale != "2" and actual == (authored[0], "0", authored[2]))


# Every name that the player writes in look_assist.dynamic.sample_start. Logs of older builds have the first group only.
_SAMPLE_FIELDS = ("cut_in", "cut_out", "anchor", "exp", "temp", "tint", "raw_fixes_enabled", "inputs_sha256")
_DUAL_ISO = ("dual_iso_mode", "dual_iso_interp", "dual_iso_alias_map", "dual_iso_fullres")


def _dual_iso(selection):
    return tuple(selection[key] for key in _DUAL_ISO)


def dynamic_replay(rows, arm):
    """Validate the sampling -> refresh request -> Play chain and return its comparable fields.

    A refresh request is not evidence of presented pixels. Check the captured output separately.
    """
    events = []
    refresh_position = play_position = None
    binding = generation = None
    cut_in = cut_out = None
    selected = play_selection = None
    sampled_iso = changed_at = None     # the Dual ISO selection sampled, and the line of the first one shown after it that differs
    launch_raw = launch_inputs = sampler_digest = samples = None
    launch = {}
    landed = {}
    playing = False     # from the start of a Play to its Stop, whatever happens to the grade meanwhile
    stopping = False    # inside the toggled handler of a Stop
    state = "idle"
    for number, _stamp, event, fields in rows:
        # Reject ambiguous selectors BEFORE filtering for Play or a ready refresh.
        # parse_log gives a name that stands twice no value. Its other spelling is named too.
        doubled = {"event"} | {key.casefold() for key, value in fields.items() if value is None}
        ambiguous = [key for key in fields if key.casefold() in doubled]
        if ambiguous:
            return events, f"{arm}: ambiguous {event} at line {number}: {', '.join(ambiguous)}"
        if event in _PLAY_EVENTS:
            if fields.get("checked") not in ("0", "1"):
                return events, f"{arm}: invalid {event}.checked at line {number}"
            if event.startswith("play.triggered.") and fields.get("action_checked") != fields["checked"]:
                return events, f"{arm}: mismatched Play action at line {number}"
            if fields["checked"] == "0":
                if state in _PLAY_STARTING:
                    return events, f"{arm}: interrupted Play at line {number}"
            # Only the toggled handler stops a Play, and only once it has run to its end. A triggered pair alone stops nothing.
            if stopping != (event == "play.toggled.end" and fields["checked"] == "0"):
                return events, f"{arm}: incomplete Stop at line {number}"
            if fields["checked"] == "0":
                stopping = event == "play.toggled.begin"
                if event == "play.toggled.end":
                    playing = False
                continue
        if event in ("look_assist.dynamic.toggle", "look_assist.toggle.begin", "look_assist.toggle.end"):
            if fields.get("checked") not in ("0", "1"):
                return events, f"{arm}: invalid {event}.checked at line {number}"
        if event == "frame_refresh.request" and not fields.get("reason"):
            return events, f"{arm}: invalid refresh reason at line {number}"
        analysis = event in ANALYSIS_START_EVENTS or event in ("look_assist.setSliders.begin", "look_assist.setSliders.end")
        # Either direction of a toggle clears the curve. The end of a switch-on comes after the new sample_start.
        ended = (analysis or event in ("look_assist.dynamic.sample_rejected", "look_assist.dynamic.sample_start",
                                       "look_assist.dynamic.toggle", "look_assist.toggle.begin")
                 or (event == "look_assist.toggle.end" and fields["checked"] == "0")
                 or (event == "frame_refresh.request"
                     and fields["reason"] in ("look-assist-dynamic-off", "playback-scale-factor-change",
                                              "playback-quality-mode-change")))
        if ended:
            # A later good chain cannot repair a Play that lost its grade while it started.
            if state in _PLAY_STARTING:
                return events, f"{arm}: {event} during the start of a Play at line {number}"
            state = "idle"
        if analysis:
            selected = None
            continue
        if event == VISUAL_STATE_EVENT:
            if state in _PLAY_STARTING:
                return events, f"{arm}: ambiguous selection during Play at line {number}"
            selected = fields
            keys = DYNAMIC_INPUT_FIELDS
            for key, choices in _INPUT_CHOICES.items():
                if _int_or_none(fields.get(key)) not in choices:
                    return events, f"{arm}: invalid {event}.{key} at line {number}"
            # Black is recorded in tenths of a RAW unit. White uses whole units.
            if int(fields["raw_black"]) >= 10 * int(fields["raw_white"]):
                return events, f"{arm}: invalid RAW level order at line {number}"
            if sampled_iso and changed_at is None and _dual_iso(selected) != sampled_iso:
                changed_at = number
        elif event == "look_assist.dynamic.sample_rejected":
            continue
        elif event == "look_assist.dynamic.sample_start":
            # The selection sampled is the one that the request itself records, and in an older log the one shown before it. One that is
            # first shown later proves nothing about this sample.
            # An older log is one with no other text at all: whatever the player does not write here may be a damaged record of the selection.
            unknown = [key for key in fields if key not in _SAMPLE_FIELDS + _DUAL_ISO]
            if unknown:
                return events, f"{arm}: {event} at line {number} has text that is none of its fields: {', '.join(unknown)}"
            missing = [key for key in _DUAL_ISO if key not in fields]
            older = len(missing) == len(_DUAL_ISO)
            if missing and not older:
                return events, f"{arm}: {event} at line {number} records only a part of the Dual ISO selection, missing: {', '.join(missing)}"
            invalid = [key for key in _DUAL_ISO if not older and _int_or_none(fields[key]) not in _INPUT_CHOICES[key]]
            if invalid:
                return events, f"{arm}: invalid Dual ISO selection in {event} at line {number}: {', '.join(invalid)}"
            sampled_iso, changed_at = selected and _dual_iso(selected) if older else _dual_iso(fields), None
            launch_raw = fields.get("raw_fixes_enabled")
            launch_inputs = fields.get("inputs_sha256")
            keys = _SAMPLE_FIELDS
            if fields.get("raw_fixes_enabled") not in ("0", "1"):
                return events, f"{arm}: missing or invalid RAW correction status at line {number}"
            cut_in, anchor, cut_out = (_int_or_none(fields.get(k)) for k in ("cut_in", "anchor", "cut_out"))
            # A one-frame cut returns the anchor copy without sampling another frame.
            if (None in (cut_in, anchor, cut_out) or not 0 <= cut_in <= anchor <= cut_out < 2147483647
                    or cut_in == cut_out):
                return events, f"{arm}: invalid sample schedule at line {number}"
            state = "sampling"
        elif event == "look_assist.dynamic.sampler":
            # The sampler's own record of the curve it gave. How and how fast it sampled may differ between the arms.
            if state in ("sampled", "completed", "refreshed", "starting", "toggled", "triggering", "played"):
                return events, f"{arm}: a sampler record without its own request at line {number}"
            # A time in another spelling would read as a record from before the times, in both arms alike.
            unknown = [key for key in fields if key not in _SAMPLER_FIELDS]
            if unknown:
                return events, f"{arm}: {event} at line {number} has text that is none of its fields: {', '.join(unknown)}"
            sampler_digest = fields.get("curve_sha256")
            samples = None
            mode, fallback = fields.get("mode"), fields.get("fallback")
            if (mode not in ("child", "inprocess") or not fallback or (mode == "child" and fallback != "none")
                    or not re.fullmatch(r"0|[1-9][0-9]{0,18}", fields.get("elapsed_ms") or "")
                    or int(fields["elapsed_ms"]) >= 2**63
                    or not re.fullmatch(r"none|[a-f0-9]{64}", sampler_digest or "")):
                return events, f"{arm}: invalid sampler record at line {number}"
            times = [fields[key] or "" for key in _SAMPLER_TIMES if key in fields]
            if times and (len(times) != len(_SAMPLER_TIMES)
                          or not all(re.fullmatch(r"-1|0|[1-9][0-9]{0,18}", value) and int(value) < 2**63 for value in times)):
                return events, f"{arm}: invalid times of the sampler child at line {number}"
            if times:
                launched, first, last, samples, cpu, read = map(int, times)
                # A child reports each frame of its schedule once. A sampler that ran in the player has no child to tell of.
                possible = _schedule_has(cut_out - cut_in, samples) if state == "sampling" else 2 <= samples <= _MAX_SAMPLES
                if (set(times) != {"-1"} if mode == "inprocess" else
                        not possible or not _child_can_have(launched, first, last, int(fields["elapsed_ms"]), samples, cpu, read)):
                    return events, f"{arm}: impossible times of the sampler child at line {number}"
            if state == "sampling":
                state = "sampled"
            continue
        elif event == "look_assist.dynamic.sample_complete":
            keys = ("keyframes", "dynamic", "measured_keyframes", "measured_dynamic", "trim_exp", "trim_temp", "trim_tint",
                    "curve_source", "keys", "measured_keys", "curve_sha256", "binding_sha256", "inputs_sha256",
                    ) + tuple(_PLAY_CONTROLS.values())
            landed = fields
            binding = fields.get("binding_sha256")
            generation = fields.get("open_generation")
            # The first open of a clip makes the generation 1.
            if (fields.get("measured") != "1" or not re.fullmatch(r"[1-9][0-9]{0,19}", generation or "")
                    or int(generation) >= 2**64):
                return events, f"{arm}: incomplete sampling or missing clip generation at line {number}"
            if state != "sampled":
                return events, f"{arm}: invalid dynamic completion at line {number}"
            # Auto Next keeps an edited saved curve over the measurement. That curve can start before the cut, end after it,
            # and have more keys than the cut has frames.
            saved_edit = fields.get("curve_source") == "saved_edit"
            count = _int_or_none(fields.get("keyframes"))
            # GUI jobs use the default LookAssistDynamicConfig cap of 48. A receipt can hold 256 keys.
            measured_cap = min(48, cut_out - cut_in + 1)
            if (not count or not 1 <= count <= (256 if saved_edit else measured_cap)
                    or fields.get("dynamic") != str(int(count > 1))):
                return events, f"{arm}: invalid dynamic completion at line {number}"
            delivered = _curve_keys(fields.get("keys"), *((0, 2147483647) if saved_edit else (cut_in, cut_out)))
            sampled = _curve_keys(fields.get("measured_keys"), cut_in, cut_out)
            if (not delivered or not sampled or len(delivered) != count or len(sampled) > measured_cap
                    or fields.get("measured_keyframes") != str(len(sampled))
                    or fields.get("measured_dynamic") != str(int(len(sampled) > 1))):
                return events, f"{arm}: missing or invalid curve keys at line {number}"
            if not _fits_cut(sampled, cut_in, cut_out, anchor, launch["exp"]):
                return events, f"{arm}: the measured keys are neither the anchor nor a curve over the cut at line {number}"
            if sampler_digest != _curve_sha256(fields["measured_keys"]):
                return events, f"{arm}: the sampler record contradicts the measured keys at line {number}"
            # Each key of a measured curve is one of the frames that were sampled. A single key is the anchor, sampled or not.
            if (samples or -1) != -1 and len(sampled) > 1 and not _schedule_has(cut_out - cut_in, samples, [key[0] - cut_in for key in sampled]):
                return events, f"{arm}: {samples} samples of the cut cannot give the measured keys at line {number}"
            if fields.get("curve_sha256") != _curve_sha256(fields["keys"]):
                return events, f"{arm}: curve_sha256 is not the digest of the keys at line {number}"
            if fields.get("inputs_sha256") != launch_inputs:
                return events, f"{arm}: the completion belongs to another request at line {number}"
            if saved_edit:
                # Mirrors curveSpansCut. An edit that ends up as the measured curve is logged as measured.
                if (count < 2 or not (delivered[0][0] < cut_out and delivered[-1][0] > cut_in)
                        or delivered == sampled):
                    return events, f"{arm}: the saved edit is not one the player keeps for this cut at line {number}"
            else:
                trim = [_int_or_none(fields.get("trim_" + k)) for k in _SLIDER_LIMITS]
                # Any other delivered curve is this measurement, moved by the trim the user made meanwhile.
                if None in trim or delivered != _trimmed(sampled, trim):
                    return events, f"{arm}: the delivered keys are not the measured keys plus the trim at line {number}"
                if fields.get("curve_source") != ("measured" if delivered == sampled else "live_trim"):
                    return events, f"{arm}: curve_source contradicts the keys at line {number}"
            state = "completed"
        elif event == "frame_refresh.request" and fields.get("reason") == "look-assist-dynamic-ready":
            keys = ("position",)
            if (state != "completed" or fields.get("reset_current") != "1"
                    or fields.get("file_loaded") != "1" or fields.get("play_checked") != "0"):
                return events, f"{arm}: invalid dynamic refresh request at line {number}"
            refresh_position = _int_or_none(fields.get("position"))
            if refresh_position is None or not cut_in <= refresh_position <= cut_out:
                return events, f"{arm}: invalid refresh position at line {number}"
            state = "refreshed"
        elif event == "play.toggled.begin" and fields.get("checked") == "1":
            keys = ("position",)
            if state not in ("refreshed", "played"):
                return events, f"{arm}: Play at line {number} preceded dynamic completion or refresh request"
            if playing:
                return events, f"{arm}: Play at line {number} without a Stop after the one before"
            if not sampled_iso:
                return events, f"{arm}: no Dual ISO selection is known for the sample, neither recorded nor shown before it, at Play at line {number}"
            # The binding names the selection that was sampled. Repeating it proves nothing for another one, also when that is undone.
            if changed_at is not None:
                return events, f"{arm}: the Dual ISO selection changed at line {changed_at}, with no new sample before Play at line {number}"
            if selected and _dual_iso(selected) != sampled_iso:
                return events, f"{arm}: the Dual ISO selection shown before Play at line {number} is not the one the sample records"
            playing = True
            position = _int_or_none(fields.get("position"))
            if (fields.get("file_loaded") != "1" or fields.get("cut_in") != str(cut_in + 1)
                    or fields.get("cut_out") != str(cut_out + 1)):
                return events, f"{arm}: missing clip or changed Play range at line {number}"
            if position is None or not cut_in <= position <= cut_out:
                return events, f"{arm}: invalid Play position at line {number}"
            # A subsequent resume can start later. Only the first Play after each
            # completed refresh is evidence that playback began on that frame.
            if state == "refreshed" and position != refresh_position:
                return events, f"{arm}: Play at line {number} started at {position}, refreshed {refresh_position}"
            play_selection = selected
            play_position = position
            state = "starting"
        elif event == "play.toggled.end":
            keys = ("position",)
            if state != "starting" or _int_or_none(fields.get("position")) != play_position:
                return events, f"{arm}: missing or changed Play toggle at line {number}"
            state = "toggled"
        elif event == "play.triggered.begin":
            keys = ("position",)
            if (state != "toggled" or fields.get("file_loaded") != "1"
                    or fields.get("cut_in") != str(cut_in + 1) or fields.get("cut_out") != str(cut_out + 1)
                    or _int_or_none(fields.get("position")) != play_position):
                return events, f"{arm}: missing or changed Play trigger at line {number}"
            state = "triggering"
        elif event == "play.triggered.end":
            # The triggered handler can wrap to the first frame after the toggle.
            keys = ("position",) + _PLAY_RUNTIME + tuple(_PLAY_CONTROLS)
            for key in _PLAY_RUNTIME:
                valid = {"play_iso": ("0", "1", "2"), "play_scale": ("1", "2", "4", "8")}.get(key, ("0", "1"))
                if fields.get(key) not in valid:
                    return events, f"{arm}: invalid runtime {key} at line {number}"
            if not _runtime_matches_selection(play_selection, fields):
                return events, f"{arm}: runtime Dual ISO contradicts selected controls at line {number}"
            if any(not fields.get(key) == landed.get(shown) == play_selection.get(shown) for key, shown in _PLAY_CONTROLS.items()):
                return events, f"{arm}: the RAW levels at Play are not those measured and shown at line {number}"
            if (state != "triggering" or fields.get("play_raw") != launch_raw
                    or fields.get("binding_sha256") != binding or fields.get("open_generation") != generation
                    or _int_or_none(fields.get("position")) != play_position):
                return events, f"{arm}: missing or changed Play start at line {number}"
            state = "played"
        else:
            continue
        for key in keys:
            if key in ("curve_source", "keys", "measured_keys"):
                continue  # checked above
            if key in ("inputs_sha256", "curve_sha256", "binding_sha256"):
                if not re.fullmatch(r"[a-f0-9]{64}", fields.get(key) or ""):
                    return events, f"{arm}: missing or invalid {event}.{key} at line {number}"
            elif (not re.fullmatch(r"0|-?[1-9][0-9]{0,9}", fields.get(key) or "")
                  or not -2147483648 <= int(fields[key]) <= 2147483647):
                return events, f"{arm}: invalid {event}.{key} at line {number}"
        if event == "look_assist.dynamic.sample_start":
            launch = {k: int(fields[k]) for k in _SLIDER_LIMITS}
        if event in ("look_assist.dynamic.sample_start", "look_assist.dynamic.sample_complete"):
            # MainWindow records each manual offset as current slider minus launch.
            for key, (low, high) in _SLIDER_LIMITS.items():
                offset = int(fields["trim_" + key]) if state == "completed" else 0
                if not low <= launch[key] + offset <= high:
                    return events, f"{arm}: invalid slider {key} at line {number}"
        events.append((event, {key: fields[key] for key in keys}))
    if state != "played":
        return events, f"{arm}: missing completed dynamic sampling, refresh request or playback"
    return events, None


def measures(rows):
    """The numbers a table needs: wait_ms, the apply.timing fields, and the control block gap (None when unreadable)."""
    out = {}
    apply_stamp = None
    dynamic_stamp = None
    previous = None
    apply_clock_ok = dynamic_clock_ok = True
    for _number, stamp, event, fields in rows:
        if previous is not None and _gap_ms(previous, stamp) is None:
            if apply_stamp is not None:
                apply_clock_ok = False
            if dynamic_stamp is not None:
                dynamic_clock_ok = False
        previous = stamp
        if event == "look_assist.dynamic.sample_start":
            out.pop("dynamic_ms", None)
            dynamic_stamp = stamp
            dynamic_clock_ok = True
        elif event == "look_assist.dynamic.sample_rejected":
            dynamic_stamp = None
            out.pop("dynamic_ms", None)
        elif event == "look_assist.dynamic.sample_complete" and dynamic_stamp is not None:
            out["dynamic_ms"] = _gap_ms(dynamic_stamp, stamp) if dynamic_clock_ok else None
            dynamic_stamp = None
        if event == "gui_smoke.look_assist_settle" and "wait_ms" not in out:
            out["wait_ms"] = _int_or_none(fields.get("wait_ms"))
        elif event == "look_assist.apply.timing" and "timing" not in out:
            out["timing"] = dict(fields)
        elif event in ("look_assist.toggle.frame_ready_apply", "look_assist.setSliders.frame_ready_apply") and apply_stamp is None:
            apply_stamp = stamp
        elif event == "look_assist.apply.result" and apply_stamp is not None and "result_gap_ms" not in out:
            out["result_gap_ms"] = _gap_ms(apply_stamp, stamp) if apply_clock_ok else None
        elif event == "look_assist.toggle.end" and apply_stamp is not None and "toggle_gap_ms" not in out:
            out["toggle_gap_ms"] = _gap_ms(apply_stamp, stamp) if apply_clock_ok else None
    return out


def run(control_text, treatment_text, require_walk=False, require_surface_search=False, require_dynamic=False):
    failures = []
    replays = {}
    for role, text in (("control", control_text), ("treatment", treatment_text)):
        if re.search(r"\r(?!\n)|[\v\f\x1c-\x1e\x85\u2028\u2029]", text):
            failures.append(f"{role}: unsupported log record separator")
    control = parse_log(control_text, strict_inputs=require_dynamic)
    treatment = parse_log(treatment_text, strict_inputs=require_dynamic)
    for rows, arm in ((control, "control"), (treatment, "treatment")):
        # Every event name in the player is made of these characters. A damaged name would pass as an event that is not read.
        failures.extend(f"{arm}: invalid event name {event} at line {number}"
                        for number, _stamp, event, _fields in rows if event and not re.fullmatch(r"[A-Za-z0-9_.]+", event))
        failures.extend(requirement_failures(rows, arm, require_walk, require_surface_search))
        if require_dynamic:
            replays[arm], dynamic = dynamic_replay(rows, arm)
            if dynamic:
                failures.append(dynamic)
        play = play_after_landing_failure(rows, arm)
        if play:
            failures.append(play)
    differences = compare_rows(control, treatment)
    if require_dynamic and replays["control"] != replays["treatment"]:
        differences.append("dynamic sampling, refresh or playback differs: %s" % replays)
    if require_dynamic:
        differences.extend(_name_differences(control_text, treatment_text))
    return {
        "verdict": "identical" if not failures and not differences else "differs",
        "failures": failures,
        "differences": differences,
        "control": measures(control),
        "treatment": measures(treatment),
    }


def _print_line(text):
    """Print text that can come from a log. No encoding of stdout may stop a refusal, so what is not ASCII is written as an escape."""
    print(text.encode("ascii", "backslashreplace").decode("ascii"))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("control", help="control arm smoke-run.log")
    parser.add_argument("treatment", help="treatment arm smoke-run.log")
    parser.add_argument("--require-walk", action="store_true", help="fail if either arm has post_walk_ran=0")
    parser.add_argument("--require-surface-search", action="store_true", help="fail unless both arms have surface_search=converged")
    parser.add_argument("--require-dynamic", action="store_true", help="compare sampling inputs, keyframe summaries and positions, require a refresh request before Play")
    parser.add_argument("--json", action="store_true", help="print the whole report as JSON")
    args = parser.parse_args(argv)
    try:
        with open(args.control, encoding="utf-8", errors="replace", newline="") as handle:
            control_text = handle.read()
        with open(args.treatment, encoding="utf-8", errors="replace", newline="") as handle:
            treatment_text = handle.read()
    except OSError as error:
        print("UNREADABLE %s" % error, file=sys.stderr)
        return 2
    report = run(control_text, treatment_text, args.require_walk, args.require_surface_search, args.require_dynamic)
    if args.json:
        print(json.dumps(report, indent=1, sort_keys=True))
    else:
        print(report["verdict"])
        for line in report["failures"] + report["differences"]:
            _print_line("  " + line)
    return 0 if report["verdict"] == "identical" else 1


if __name__ == "__main__":
    sys.exit(main())
