"""Check event order in one hash-verified full-resolution Keyframed GUI run.

This reader judges logs written by this app. It checks the order of events and
the contradictions it lists, not every possible one. A log that was changed or
written by hand is outside what it promises.

Use the launch receipt's log digest. Requires fresh sampling. Cached or static
looks are ineligible for this diagnostic. Use
--require-measured for integrated logs with sampler and Play evidence.
It requires the untrimmed curve to match and the grade binding to survive
Play in this run. Use --require-play-scale for new full-resolution comparisons.
It includes the measured checks and requires the effective scale at Play.
Older logs without that field can still describe preparation and the grade.
With --require-measured or --require-play-scale the sampling's request and its
delivery must name one inputs_sha256. The default mode does not compare them.
An older log names it in the request only; there the order of the events alone
joins the two.
In every mode the log must show that the measured Play went on and ended: its
playback_smoke.summary, of at least two frames. A log cut off before that is
refused. That record is also where Play ends for the checks below. A stop that
only begins, or the line of a trigger alone, does not end it.
The summary counts only whole: its line ends, something follows it, and its last
field, run_nonce, is the nonce the launcher gave the app (--nonce), in full and
in the same letter case. For an app that ran without one that is "none". Another
nonce, one cut short or a log without that field is refused.
A printed curve must follow the app's own rules for each keyframe and lie inside
the cut, in every mode. With the measured checks, these logged grade changes
during Play refuse the run: the smoke exposure step, a look applied, a Look
Assist box clicked. Other changes of the grade are not looked for. An exposure
step that the app did not make (applied=0) changes nothing, also where the app
warns that its setting is invalid.
Compare the returned curve digest across legs separately.
The binding includes live controls and can differ across debayer choices. No launch,
writes, performance credit or inference of the actual rendering backend.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re

if __package__:
    from .playback_handoffs import LIMIT, check_nonce, number, physical_lines, record_at, record_fields, require
else:
    from playback_handoffs import LIMIT, check_nonce, number, physical_lines, record_at, record_fields, require


SAMPLE = "look_assist.dynamic.sample_start"
DONE = "look_assist.dynamic.sample_complete"
CHECK = "automation.look_assist_precheck"
SETTLE = "gui_smoke.look_assist_settle"
RESERVE = "play_gate.reserved"
PLAY = "playback_smoke.start"
TIMED = "playback_smoke.measured_session"   # the app names the Play it timed, once, after starting it
ENDED = "playback_smoke.summary"   # written when that Play's session closes
ORDER = [SAMPLE, DONE, CHECK, SETTLE, CHECK, RESERVE, PLAY, TIMED, ENDED]
SAMPLER = "look_assist.dynamic.sampler"
TOGGLE = ("play.toggled.begin", "play.toggled.end")
TRIGGER = ("play.triggered.begin", "play.triggered.end")
MEASURED_ORDER = [SAMPLE, SAMPLER, DONE, CHECK, SETTLE, CHECK, RESERVE, TOGGLE[0], PLAY,
                  TOGGLE[1], *TRIGGER, TIMED, ENDED]
# Exposure, temperature and tint of one keyframe, as LookAssistKeyframeCurve::parse() takes them.
KEY_LIMITS = ((-400, 400), (2000, 10000), (-100, 100))
BASE = (r"playback_smoke\.(?:start|measured_session|summary)\b|interaction_trace event=("
        r"look_assist\.dynamic\.sample_\w+|automation\.look_assist_precheck|"
        r"gui_smoke\.look_assist_(?:safety_fallback_)?settle|play_gate\.\w+")
EVENT = re.compile(BASE + r")\b")
# Ways the app says the grade was changed: the smoke run's own exposure step, a look applied, a Look Assist box clicked.
EXPOSURE_STEP = "gui_smoke.mid_session_exposure_change"
LOOK_CHANGES = ("look_assist.apply.result", "look_assist.toggle.begin", "look_assist.dynamic.toggle")
MEASURED_EVENT = re.compile(BASE + r"|look_assist\.dynamic\.sampler|play\.(?:toggled|triggered)\.\w+|"
                            + "|".join(map(re.escape, LOOK_CHANGES)) + r")\b|" + re.escape(EXPOSURE_STEP) + r"\b")
CURVE_TEXT = re.compile(r"(?:-?\d+(?::-?\d+){3})(?:;-?\d+(?::-?\d+){3})*", re.ASCII)


def valid_curve(keys, first, last):
    """The app's own rules for each keyframe, and every keyframe inside the cut. Frames count from 0. The app's cap of 256
    keyframes is not repeated here: its sampler never makes more than 48."""
    if not CURVE_TEXT.fullmatch(keys):
        return False
    points = [[int(value) for value in key.split(":")] for key in keys.split(";")]
    frames = [point[0] for point in points]
    return (";".join(":".join(map(str, point)) for point in points) == keys
            and first <= frames[0] and frames[-1] <= last and all(a < b for a, b in zip(frames, frames[1:]))
            and all(low <= value <= high for point in points for value, (low, high) in zip(point[1:], KEY_LIMITS)))


def measured_grade(rows, *, require_play_scale=False):
    sampling, sampler, done, initial, _, _, _, toggle, play, toggled, trigger, triggered, _, _ = rows
    for fields, key in ((sampling, "inputs_sha256"), (done, "curve_sha256"), (done, "binding_sha256")):
        require(re.fullmatch("[0-9a-f]{64}", fields.get(key, "")), "missing or invalid grade digest")
    # The app prints the digest of the sampling's inputs when it asks for the sampling and again when the grade is delivered.
    require(done.get("inputs_sha256", sampling["inputs_sha256"]) == sampling["inputs_sha256"],
            "the delivered grade is not of the sampling that was asked for")
    mode = sampler.get("mode")
    fallback = sampler.get("fallback", "")
    require(mode in ("child", "inprocess") and re.fullmatch("[a-z0-9_]+", fallback)
            and (mode != "child" or fallback == "none"), "inconsistent sampler status")
    require(done.get("measured") == "1" and sampler.get("curve_sha256") == done["curve_sha256"]
            and all(done.get(k) == "0" for k in ("trim_exp", "trim_temp", "trim_tint")),
            "partial or changed curve")
    # The app prints both curves and says which one it delivered. The digest is the SHA-256 of the same text.
    keys = done.get("keys", "")
    require(done.get("curve_source") == "measured" and keys == done.get("measured_keys")
            and CURVE_TEXT.fullmatch(keys)
            and done.get("measured_dynamic") == "1"
            and done["keyframes"] == done.get("measured_keyframes") == str(keys.count(";") + 1)
            and hashlib.sha256(keys.encode()).hexdigest() == done["curve_sha256"],
            "delivered curve is not the measured one")
    require(valid_curve(keys, int(play["cut_in"]) - 1, int(play["cut_out"]) - 1), "no valid keyframe curve in the cut")
    # The preparation clock starts before the clip opens, so it contains the whole sampling.
    sampling_ms = number(sampler.get("elapsed_ms", ""), 2**63 - 1)
    require(sampling_ms <= int(initial["wait_ms"]), "sampling took longer than the preparation around it")
    number(done.get("open_generation", ""))
    require(triggered.get("open_generation") == done["open_generation"]
            and triggered.get("binding_sha256") == done["binding_sha256"], "grade changed before Play")
    for row in (toggle, toggled, trigger, triggered):
        require(row.get("checked") == "1" and row.get("position") == play["position"], "Play moved or stopped")
    for row in (toggle, trigger):
        require(row.get("file_loaded") == "1" and row.get("cut_in") == play["cut_in"]
                and row.get("cut_out") == play["cut_out"], "Play cut changed")
    require(trigger.get("action_checked") == triggered.get("action_checked") == "1"
            and triggered.get("play_raw") == sampling.get("raw_fixes_enabled"), "Play settings changed")
    runtime = {key: number(triggered.get("play_" + key, ""), 2 if key == "iso" else 1)
               for key in ("raw", "iso", "interp", "alias", "fullres", "force_mean", "disable_alias")}
    # The requested scale alone cannot attest to the setting used when
    # applying DualIsoPlaybackPolicy. Its alias override requires x4 or x8.
    if require_play_scale or "play_scale" in triggered:
        require(triggered.get("play_scale") == play.get("scale_request") == "1",
                "missing or inconsistent full-resolution Play scale")
        require(runtime["disable_alias"] == 0, "alias override at full resolution")
        runtime["scale"] = 1
    return dict(sampler=mode, fallback=fallback, sampling_ms=sampling_ms,
                inputs_sha256=sampling["inputs_sha256"], curve_sha256=done["curve_sha256"],
                binding_sha256=done["binding_sha256"], runtime=runtime)


def verify(raw, digest, *, nonce, require_measured=False, require_play_scale=False):
    require_measured = require_measured or require_play_scale
    require(0 < len(raw) <= LIMIT and b"\0" not in raw, "invalid log size or encoding")
    require(hashlib.sha256(raw).hexdigest() == digest.lower(), "receipt log digest mismatch")
    require(re.fullmatch("none|[0-9A-Za-z]{8,64}", nonce), "invalid expected nonce")     # what the app keeps of MLVAPP_RUN_NONCE
    rows = []
    whole = False
    thread = None
    event, order = (MEASURED_EVENT, MEASURED_ORDER) if require_measured else (EVENT, ORDER)
    for line, followed in physical_lines(raw):
        match = record_at(line, event, may_warn=EXPOSURE_STEP)
        if not match:
            continue
        prefix = line[:match.start()]
        tag = match[1] or match[0]
        # Before Play a look is applied in the ordinary course, and after its summary nothing is measured any more.
        if tag == EXPOSURE_STEP:
            # A step the app refused is a warning. A step it made never is, so a warning of one is no line of the app.
            if len(rows) < len(order) or " [WARNING] " in prefix:
                require(record_fields(line, match.end())[0].get("applied") == "0", "the grade changed during Play")
            continue
        if tag in LOOK_CHANGES:
            require(len(rows) == len(order) or PLAY not in order[:len(rows)], "the grade changed during Play")
            continue
        fields, _ = record_fields(line, match.end())
        current = prefix.rsplit("[", 1)[1]
        if thread is None:
            thread = current
        require(thread == current, "events span multiple threads")
        if tag == PLAY and len(rows) < 2:
            raise ValueError("Play before keyframe delivery")
        if (require_measured and len(rows) >= len(order) - 1 and tag in (*TOGGLE, *TRIGGER)
                and fields.get("checked") == "0"):
            continue  # The stop has its own toggle around the summary and sometimes a trigger. Neither is the end.
        require(len(rows) < len(order) and tag == order[len(rows)],
                "out of order or unexpected event " + tag)
        rows.append(fields)
        whole = followed
    require(len(rows) >= len(order) - 1, "incomplete preparation or missing Play")
    # A summary in the last line may be cut short, and then it does not count.
    require(len(rows) == len(order) and whole, "the log does not show that the measured Play went on and ended")
    check_nonce(rows[-1], "summary", nonce, "wrong run or a nonce cut short, so not shown that this Play went on and ended")
    sampling, done, initial, settle, measured, reserved, play, timed, ended = (
        row for name, row in zip(order, rows) if name in ORDER)

    def read(row, key, maximum=2147483647):
        return number(row.get(key, ""), maximum)

    for row, site in ((initial, "gui-smoke"), (measured, "gui-smoke-measured")):
        require(row.get("site") == site and row.get("eligible") == "1"
                and row.get("reason") == "candidate", "ineligible preparation")
    wait = read(settle, "wait_ms", 179999)
    final = read(measured, "wait_ms", 179999)
    require(settle.get("enabled") == settle.get("diagnostics_valid") == "1"
            and wait == read(initial, "wait_ms") <= final, "inconsistent preparation time or state")
    require(reserved.get("site") == "gui-smoke-measured"
            and play.get("session") == play.get("scale_request") == "1", "unexpected run")
    require(timed == {"id": "1"}, "the prepared Play is not the measured one")
    pos = read(play, "position")
    # The hand-off reader takes the same two reasons and the same least number of frames.
    require(ended.get("session") == "1" and ended.get("reason") in ("play-stop", "visual-capture")
            and read(ended, "start_position") == pos and read(ended, "presented_frames") >= 2,
            "the summary is not one of the measured Play having gone on and ended")
    first, last = read(play, "cut_in") - 1, read(play, "cut_out") - 1
    require(0 <= first <= pos < last and read(reserved, "position") == read(settle, "position") == pos
            and read(reserved, "cut_in") == first + 1 and read(reserved, "cut_out") == last + 1
            and read(sampling, "cut_in") == first and read(sampling, "cut_out") == last
            and first <= read(sampling, "anchor") <= last, "cut or position changed")
    # Older logs do not name the source of the curve. Trimming it live is allowed here, keeping an older edit is not.
    origin = done.get("curve_source")
    require(origin is None or origin in ("measured", "live_trim")
            and (origin == "measured") == (done.get("keys") == done.get("measured_keys")), "the delivered curve is not freshly sampled")
    keys = read(done, "keyframes", 48)
    require(done.get("dynamic") == "1" and 2 <= keys <= last - first + 1, "missing dynamic curve")
    # Logs that print the curves: each must be one the app can parse, and the delivered one must hold the claimed count.
    for name in ("keys", "measured_keys"):
        if name in done:
            require(valid_curve(done[name], first, last), "no valid keyframe curve in the cut")
    require("keys" not in done or done["keys"].count(";") + 1 == keys, "the curve does not hold the claimed keyframes")
    result = dict(keyframes=keys, preparation_ms=wait, final_precheck_ms=final, position=pos)
    if require_measured:
        result.update(measured_grade(rows, require_play_scale=require_play_scale))
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--sha256", required=True)
    parser.add_argument("--nonce", required=True, help="the MLVAPP_RUN_NONCE of the launch, or none")
    parser.add_argument("--require-measured", action="store_true")
    parser.add_argument("--require-play-scale", action="store_true",
                        help="require a measured grade and full effective scale at Play")
    args = parser.parse_args()
    try:
        with args.log.open("rb") as stream:
            print(json.dumps(verify(stream.read(LIMIT + 1), args.sha256, nonce=args.nonce,
                                    require_measured=args.require_measured,
                                    require_play_scale=args.require_play_scale)))
    except (ValueError, OSError) as exc:
        parser.error(str(exc))
