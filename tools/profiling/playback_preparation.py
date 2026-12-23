"""Check event order in one hash-verified full-resolution Keyframed GUI run.

Use the launch receipt's log digest. Requires fresh sampling. Cached or static
looks and ambiguous traces are ineligible for this diagnostic. No launch,
writes, performance credit or inference of the actual rendering backend.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re

if __package__:
    from .playback_handoffs import FIELD, LIMIT, PREFIX, number, physical_lines, require
else:
    from playback_handoffs import FIELD, LIMIT, PREFIX, number, physical_lines, require


SAMPLE = "look_assist.dynamic.sample_start"
DONE = "look_assist.dynamic.sample_complete"
CHECK = "automation.look_assist_precheck"
SETTLE = "gui_smoke.look_assist_settle"
RESERVE = "play_gate.reserved"
PLAY = "playback_smoke.start"
ORDER = [SAMPLE, DONE, CHECK, SETTLE, CHECK, RESERVE, PLAY]
EVENT = re.compile(r"playback_smoke\.start\b|interaction_trace event=("
                   r"look_assist\.dynamic\.sample_\w+|automation\.look_assist_precheck|"
                   r"gui_smoke\.look_assist_(?:safety_fallback_)?settle|play_gate\.\w+)\b")


def verify(raw, digest):
    require(0 < len(raw) <= LIMIT and b"\0" not in raw, "invalid log size or encoding")
    require(hashlib.sha256(raw).hexdigest() == digest.lower(), "receipt log digest mismatch")
    rows = []
    thread = None
    for line in physical_lines(raw):
        match = EVENT.search(line)
        if not match:
            continue
        prefix = line[:match.start()]
        require(PREFIX.fullmatch(prefix) and not EVENT.search(line, match.end()), "unexpected framing")
        current = prefix.rsplit("[", 1)[1]
        if thread is None:
            thread = current
        require(thread == current, "events span multiple threads")
        tag = match[1] or PLAY
        if tag == PLAY and len(rows) < 2:
            raise ValueError("Play before keyframe delivery")
        require(len(rows) < len(ORDER) and tag == ORDER[len(rows)],
                "out of order or unexpected event " + tag)
        offset = match.end()
        fields = {}
        while offset < len(line):
            field = FIELD.match(line, offset)
            require(field and field[1] not in fields, "malformed or repeated event field")
            fields[field[1]] = field[2]
            offset = field.end()
        rows.append(fields)
    require(len(rows) == len(ORDER), "incomplete preparation or missing Play")
    sampling, done, initial, settle, measured, reserved, play = rows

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
    pos = read(play, "position")
    first, last = read(play, "cut_in") - 1, read(play, "cut_out") - 1
    require(0 <= first <= pos < last and read(reserved, "position") == read(settle, "position") == pos
            and read(reserved, "cut_in") == first + 1 and read(reserved, "cut_out") == last + 1
            and read(sampling, "cut_in") == first and read(sampling, "cut_out") == last
            and first <= read(sampling, "anchor") <= last, "cut or position changed")
    keys = read(done, "keyframes", 48)
    require(done.get("dynamic") == "1" and 2 <= keys <= last - first + 1, "missing dynamic curve")
    return dict(keyframes=keys, preparation_ms=wait, final_precheck_ms=final, position=pos)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--sha256", required=True)
    args = parser.parse_args()
    try:
        with args.log.open("rb") as stream:
            print(json.dumps(verify(stream.read(LIMIT + 1), args.sha256)))
    except (ValueError, OSError) as exc:
        parser.error(str(exc))
