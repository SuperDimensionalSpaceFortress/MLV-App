"""Inspect one retained LIGHT log after GPU playback, without opening footage.

Use the launcher's nonce and log digest. The slowest steady upload can be
an unsuccessful attempt. The largest setup and swap gap are independent
maxima. None proves a particular kernel, full resolution for every frame,
Look Assist readiness, or playback speed. Output is stdout only.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re

if __package__:
    from .playback_handoffs import LIMIT, PIPELINES, number, records, require, thousandths
else:
    from playback_handoffs import LIMIT, PIPELINES, number, records, require, thousandths


ORDER = ("start", "summary", "pace_summary", "gpu_summary", "slip_summary",
         "blur_upload_split", "gpu_window_swaps")
MARKER = re.compile(r"playback_smoke\.(" + "|".join(ORDER) + r"|pace_unpaced)\b")
PARTS = ("gen", "bind", "bufferdata", "map", "pack", "unmap", "texsub", "client", "other")
SETUP = ("program", "lut", "blur_drain", "blur_upload", "blur_check", "realloc",
         "sampling", "untimed", "none")


def frame(value, limit):
    return None if value == "-1" else number(value, limit - 1)


def upload(fields, limit):
    require(set(fields) == {"session", "frame", "total_ms", "route", "sampling_active"}
            | {name + "_ms" for name in PARTS}, "unexpected upload fields")
    route = fields["route"]
    sampling = fields["sampling_active"]
    require(route in ("pbo", "client", "pbo_then_client", "none")
            and sampling in ("0", "1", "unknown"), "invalid upload route or sampling state")
    source = frame(fields["frame"], limit)
    total = thousandths(fields["total_ms"])
    parts = {name: thousandths(fields[name + "_ms"]) for name in PARTS}
    if route == "none":
        require(source is None and not total and not any(parts.values()) and sampling == "0",
                "invalid no-upload sentinel")
        return None
    require(source is not None, "missing upload frame")
    # Nine independently rounded parts and a rounded total, each +/- 0.5 us.
    require(abs(sum(parts.values()) - total) <= 5, "inconsistent upload clocks")
    if route == "client":
        require(not any(parts[k] for k in PARTS[:-2]), "PBO timing on client route")
    elif route == "pbo":
        require(not parts["client"], "client timing on PBO route")
    else:
        require(not parts["texsub"], "successful PBO upload on fallback route")
    return dict(frame=source, route=route, total_us=total, parts_us=parts,
                sampling_during_this_present=sampling)


def inspect_log(raw, sha256, nonce, *, pace):
    require(0 < len(raw) <= LIMIT and b"\0" not in raw, "invalid log")
    require(hashlib.sha256(raw).hexdigest() == sha256.lower(), "log digest mismatch")
    require(re.fullmatch("[0-9a-fA-F]{32}", nonce), "invalid launcher nonce")
    require(pace in ("paced", "unpaced"), "invalid pacing request")
    rows = iter(records(raw, MARKER))
    data = {}
    for name in ORDER:
        tag, fields = next(rows, (None, {}))
        if name == "pace_summary" and pace == "unpaced":
            require(tag == "pace_unpaced" and fields.get("active") == "1"
                    and fields.get("run_nonce", "").lower() == nonce.lower()
                    and fields.get("drop_frame") == data["start"].get("drop_frame") == "0",
                    "unpaced receipt mismatch")
            tag, fields = next(rows, (None, {}))
        require(tag == name, "missing or misplaced " + name)
        data[name] = fields
    require(next(rows, None) is None, "extra session records")
    start, summary, timing, gpu, slip, split, swaps = data.values()
    require(summary.get("reason") == "play-stop" and summary.get("run_nonce", "").lower() == nonce.lower(),
            "wrong run or stop")
    number(start.get("start_serial", ""))
    require(start["start_serial"] == summary.get("start_serial")
            and timing.get("first_present_ms") == summary.get("first_present_ms"),
            "session mismatch")
    thousandths(timing.get("first_present_ms", ""))
    require(start.get("scale_request") == "1"
            and all(summary.get(k) == "1" for k in
                    ("scale_request_start", "scale_request_last", "scale_active_last"))
            and all(summary.get(k) == "0" for k in
                    ("gpu_texture_route_scale_clamp_active", "wrapped", "wrap_count",
                     "jump_to_first_count", "restart_count")), "scale, loop or restart")
    limit = number(summary.get("total_frames", ""))
    count = number(summary.get("presented_frames", ""))
    require(limit > 0 and count >= 2 and all(
        number(gpu.get(k + "_frames", "")) == (count if k == "gpu_texture_no_readback" else 0)
        for k in PIPELINES), "unexpected pipeline counts")
    startup = number(slip.get("present_setup_over_50ms_startup", ""))
    steady = number(slip.get("present_setup_over_50ms_steady", ""))
    maximum = thousandths(slip.get("present_setup_max_steady_ms", ""))
    part = slip.get("present_setup_max_steady_part")
    source = frame(slip.get("present_setup_max_steady_frame", ""), limit)
    require(part in SETUP and (part != "none" or (not maximum and source is None))
            and startup + steady == number(slip.get("present_setup_over_50ms", ""))
            and (maximum >= 50000 if steady else maximum <= 50000), "inconsistent setup summary")
    fresh = number(swaps.get("new_frame_swaps", ""))
    require(swaps.get("window_active") == swaps.get("telemetry_enabled") == "1"
            and number(swaps.get("frames_presented", "")) == count
            and 2 <= fresh <= min(count, number(swaps.get("swaps", ""))), "swap counts")
    return dict(log_sha256=sha256.lower(), requested_pace=pace, presented_no_readback=count,
                slowest_steady_upload_attempt=upload(split, limit),
                slowest_steady_setup=dict(frame=source, total_us=maximum, largest_part=part),
                setup_over_50ms=dict(startup=startup, steady=steady),
                new_frame_swaps=fresh,
                new_frame_max_gap_including_edges_us=thousandths(swaps.get("new_frame_max_gap_ms", "")),
                diagnostic_only="Independent maxima. No per-frame resolution, backend or readiness proof.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--sha256", required=True)
    parser.add_argument("--nonce", required=True)
    parser.add_argument("--pace", required=True, choices=("paced", "unpaced"))
    args = parser.parse_args()
    try:
        with args.log.open("rb") as stream:
            result = inspect_log(stream.read(LIMIT + 1), args.sha256, args.nonce, pace=args.pace)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
