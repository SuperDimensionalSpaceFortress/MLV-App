"""Read one independently verified smoke log and audit its renderer selections.

Supply the launcher's expected nonce, the retained log's SHA-256, native buffer
dimensions before de-squeeze, expected GpuPlaybackPipelineStatus and engine
setting. Unpaced runs also need the timing trace and the unpaced receipt.
Frame telemetry plus present trace or MLVAPP_PLAYBACK_FRAME_HANDOFFS=1
is required. Never start playback to repair missing evidence. This diagnostic
reads a bounded local file and writes only a summary to stdout. It does not
award benchmark credit, identify an executed kernel or certify display swaps.
"""
import argparse
import collections
import hashlib
import json
import re
from pathlib import Path


COLUMNS = ("serial,display,request,render_input,image_w,image_h,"
           "recon_texture_w,recon_texture_h,scale,pipeline,engine_mode,texture_presenter")
PRESENTERS = ("none", "cuda_direct", "cuda_retained", "cuda_bridge", "gl_compute", "bilinear", "unknown")
EXPECTED = {"none": {0}, "cuda_amaze": {1, 2, 3}, "gl_amaze": {4}, "bilinear": {5}}
PIPELINES = ("cpu", "gpu_preview", "gpu_recon_readback", "gpu_texture_readback",
             "gpu_texture_no_readback")
TAGS = ("start", "summary", "pace_unpaced", "gpu_summary", "handoffs", "handoff_batch",
        "present_trace_header", "present_trace")
MARKER = re.compile(r"playback_smoke\.(" + "|".join(TAGS) + r")\b")
PREFIX = re.compile(r"^\[[0-9T:.Z-]+\] \[INFO\] \[[^]\r\n]+\] $")
FIELD = re.compile(r' ([a-zA-Z0-9_]+)=("[^"\r\n]*"|[^\s"]*)(?= |$)')
LIMIT = 8 * 1024 * 1024


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def number(text, maximum=2**64 - 1):
    require(re.fullmatch(r"0|[1-9][0-9]{0,19}", text) is not None, "invalid unsigned integer")
    value = int(text)
    require(value <= maximum, "out of range")
    return value


def records(raw):
    """Ignore unrelated messages. Never skip an ambiguous, duplicate or malformed record."""
    for line in raw.decode("utf-8-sig").splitlines():
        match = MARKER.search(line)
        if not match:
            continue
        tag = match[1]
        require(PREFIX.fullmatch(line[:match.start()]) and not MARKER.search(line, match.end()),
                "unexpected log framing")
        require(line[match.end():].startswith(" "), "missing field separator")
        fields = {}
        offset = match.end()
        while offset < len(line):
            field = FIELD.match(line, offset)
            require(field and field[1] not in fields, "invalid or duplicate field")
            fields[field[1]] = field[2]
            offset = field.end()
        require(fields.get("session") == "1", "expected one smoke session")
        yield tag, fields


def audit(raw, *, sha256, nonce, width, height, pipeline, engine_mode, pace, presenter):
    require(0 < len(raw) <= LIMIT and b"\0" not in raw, "empty, oversized or binary log")
    require(hashlib.sha256(raw).hexdigest() == sha256.lower(), "log digest mismatch")
    require(re.fullmatch("[0-9a-fA-F]{32}", nonce), "invalid launcher nonce")
    require(pipeline in ("cpu", "gpu_texture_no_readback") and min(width, height) > 0
            and engine_mode >= 0, "invalid comparison settings")
    require(presenter in EXPECTED and (pipeline == "cpu") == (presenter == "none"),
            "incompatible presenter and pipeline")
    stream = records(raw)

    def take(tag):
        name, values = next(stream, (None, {}))
        require(name == tag, "missing or misplaced " + tag)
        return values

    start = take("start")
    summary = take("summary")
    require(pace in ("paced", "unpaced"), "invalid pacing")
    if pace == "unpaced":
        unpaced = take("pace_unpaced")
        require(unpaced.get("active") == "1" and unpaced.get("drop_frame") == start.get("drop_frame") == "0"
                and unpaced.get("run_nonce", "").lower() == nonce.lower(), "unpaced binding")
    gpu = take("gpu_summary")
    header = take("handoffs")
    require(summary.get("reason") == "play-stop", "abnormal stop")
    require(summary.get("run_nonce", "").lower() == nonce.lower(), "wrong run")
    require(start.get("frame_telemetry") == "1" and start.get("scale_request") == "1"
            and all(summary.get(k) == "1" for k in
                    ("scale_request_start", "scale_request_last", "scale_active_last"))
            and summary.get("gpu_texture_route_scale_clamp_active") == "0", "scale or telemetry")
    require(all(summary.get(k) == "0" for k in
                ("wrapped", "wrap_count", "jump_to_first_count", "restart_count")), "loop or restart")
    floor = number(start.get("start_serial", ""))
    require(summary.get("start_serial") == start["start_serial"], "inconsistent serial floor")
    low = number(start.get("cut_in", "")) - 1
    high = number(start.get("cut_out", "")) - 1
    require(0 <= low <= high < number(summary.get("total_frames", "")), "invalid cut")
    n = number(summary.get("presented_frames", ""), 4096)
    require(n >= 2 and str(n) == header.get("rows") == header.get("seen"), "missing or capped rows")
    require(header.get("cols") == COLUMNS, "unknown columns")
    require(set(header) == {"session", "rows", "seen", "cols"}, "unexpected header")
    counts = collections.Counter()
    presenters = collections.Counter()
    issues = collections.Counter()
    first = {}
    last_serial = 0
    previous = None
    jumps = repeats = backwards = 0
    index = 0
    displays = []
    while index < n:
        fields = take("handoff_batch")
        require(fields.get("first") == str(index)
                and set(fields) == {"session", "first", "data"}, "unexpected record or offset")
        rows = fields["data"].split(";")
        require(len(rows) == min(8, n - index), "missing or extra rows")
        for row in rows:
            parts = row.split(",")
            require(len(parts) == 12, "row shape")
            # Only the selected input and engine setting can use -1 for unknown.
            serial, display, request, source, w, h, tw, th, scale, route, mode, selected = (
                -1 if i in (3, 10) and token == "-1" else number(token)
                for i, token in enumerate(parts))
            require(route < len(PIPELINES), "unknown pipeline")
            require(selected < len(PRESENTERS), "invalid presenter")
            counts[PIPELINES[route]] += 1
            presenters[PRESENTERS[selected]] += 1
            displays.append(display)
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
            }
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
    # For unpaced legs each recorded display index must agree with the
    # corresponding timing row. The slider position can lead the display.
    tag, trace = next(stream, (None, None))
    if pace == "unpaced" or tag is not None:
        require(tag == "present_trace_header" and trace.get("rows") == str(n), "missing timing trace")
        columns = trace.get("cols", "").split(",")
        require(columns[:3] == ["i", "frame", "pos"] and len(columns) == 22, "unknown timing columns")
        for i, display in enumerate(displays):
            timing = take("present_trace")
            tokens = timing.get("row", "").split(",")
            require(len(tokens) == len(columns) and tokens[:2] == [str(i), str(display)],
                    "timing trace and handoffs disagree")
        require(next(stream, None) is None, "extra evidence")
    for label in PIPELINES:
        require(counts[label] == number(gpu.get(label + "_frames", ""), n), "pipeline totals disagree")
    return dict(rows=n, pace=pace, timing_ids_checked=tag is not None, pipeline_counts=dict(counts), issue_counts=dict(issues),
                presenter_counts=dict(presenters), first_issue_index=first, skipped_input_indices=jumps,
                repeated_inputs=repeats, backwards_inputs=backwards,
                kernel_execution="unverified", display_swaps="unverified")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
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
