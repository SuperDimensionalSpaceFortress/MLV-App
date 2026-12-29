"""Compare settled GUI controls and independently computed batch controls.

Set MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT=1 for the GUI settle exercise and
the batch render. Supply the profile JSON, batch stdout and one or more
--receipt-parity reports for the profile's look_assist_receipt_xml.
Use --rendered to supply the exported file.
"""
import argparse
from decimal import Decimal, InvalidOperation
import hashlib
import json
import ntpath
import posixpath
import re
import math
import struct
from pathlib import Path, PurePosixPath, PureWindowsPath
import xml.etree.ElementTree as ET


SLIDERS = ("exposure", "contrast", "pivot", "temperature", "tint", "vibrance",
           "shadows", "highlights", "raw_black", "raw_white", "chroma_smooth")
FIELDS = SLIDERS + ("analysis_frame", "scene", "curve", "fallback")


def verify_applied_grade(grade, controls):
    """Match the native base grade before the renderer applies per-frame overrides."""
    if not isinstance(grade, str):
        raise ValueError("Missing applied grade")
    match = re.fullmatch(
        r"\[BATCH\] GRADE exposure=(-?[0-9]+\.[0-9]{4}) contrast=(-?[0-9]+\.[0-9]{4})"
        r" pivot=(-?[0-9]+\.[0-9]{4}) kelvin=([0-9]+\.[0-9]) tint=(-?[0-9]+\.[0-9]{2})"
        r" clarity=-?[0-9]+\.[0-9]{4} vibrance=(-?[0-9]+\.[0-9]{4}) saturation=-?[0-9]+\.[0-9]{4}"
        r" shadows=(-?[0-9]+\.[0-9]{4}) highlights=(-?[0-9]+\.[0-9]{4})"
        r" sharpen=-?[0-9]+\.[0-9]{4} camMatrix=-?[0-9]+ gamut=-?[0-9]+ tonemap=-?[0-9]+"
        r" gamma=-?[0-9]+\.[0-9]{4} lut=-?[0-9]+ filter=-?[0-9]+ vignette=-?[0-9]+"
        r" exr=-?[0-9]+ agx=-?[0-9]+ transfer=.*", grade)
    if not match:
        raise ValueError("Malformed applied grade")
    names = ("exposure", "contrast", "pivot", "temperature", "tint", "vibrance", "shadows", "highlights")
    if any(type(controls[k]) is not int or abs(controls[k]) > 100000 for k in names):
        raise ValueError("Invalid grade controls")
    exp, contrast, pivot, kelvin, tint, vibrance, shadows, highlights = (controls[k] for k in names)
    if not -100 <= vibrance <= 100:
        raise ValueError("Invalid vibrance")
    # ReceiptGradeMapping.h and raw_processing.c. The engine stores scaled
    # contrast and nonlinear tint. Compare at gradeFingerprint's precision.
    expected = (exp / 100 + 1.2, contrast / 100 * 0.65, pivot / 100, kelvin,
                math.copysign((abs(tint) / 100) ** 1.75 * 10, tint),
                ((vibrance + 100) / 100) ** math.log2(3.6),
                shadows * 1.5 / 100, highlights * 1.5 / 100)
    for name, actual, target in zip(names, match.groups(), expected):
        tolerance = 0.005 if name == "tint" else 0.00005
        if abs(float(actual) - target) > tolerance + 1e-12:
            raise ValueError(f"Applied grade differs from slider {name}")


def load_record(text):
    def unique(pairs):
        record = {}
        for name, value in pairs:
            if name in record:
                raise ValueError(f"Repeated evidence field {name}")
            record[name] = value
        return record
    return json.loads(text, object_pairs_hook=unique)


def keyframe_count(curve):
    # Accept exactly the format written by LookAssistKeyframeCurve::serialize.
    if not curve:
        return 0
    entries = curve.split(";")
    if len(entries) > 256:
        raise ValueError("Too many keyframes")
    last = -1
    for entry in entries:
        fields = entry.split(":")
        if len(fields) != 4 or any(not re.fullmatch(r"0|-?[1-9][0-9]{0,9}", s) for s in fields):
            raise ValueError("Invalid keyframe encoding")
        frame, exposure, kelvin, tint = map(int, fields)
        if not (last < frame <= 2147483647 and -400 <= exposure <= 400
                and 2000 <= kelvin <= 10000 and -100 <= tint <= 100):
            raise ValueError("Keyframe outside supported bounds")
        last = frame
    return len(entries)


def gradation_coordinate(token):
    # Both Curves and ReceiptGradeApplier use QString::toFloat. Reject range
    # errors instead of letting distinct numbers collapse to infinity or zero.
    try:
        value, = struct.unpack("!f", struct.pack("!f", float(token)))
        if not math.isfinite(value) or (value == 0 and Decimal(token) != 0):
            raise ValueError("Gradation coordinate out of range")
        return value
    except (InvalidOperation, OverflowError, struct.error) as exc:
        raise ValueError("Invalid gradation number") from exc


def gradation_channels(value):
    # Preserve channel and point order at the renderer's binary32 precision.
    if not isinstance(value, str):
        raise ValueError("Missing gradation")
    channels = []
    # An older widget left an empty blue channel after the third
    # separator. Four separators include the optional final terminator.
    if value.count("?") == 4:
        value = value.removesuffix("?")
    for channel in value.split("?"):
        if not channel:
            channels.append(())
            continue
        # QString::toFloat ignores outer whitespace on each coordinate.
        tokens = [token.strip() for token in channel.removesuffix(";").split(";")]
        if (len(tokens) % 2 or any(not re.fullmatch(
                r"[+-]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?", n)
                for n in tokens)):
            raise ValueError("Invalid gradation coordinates")
        channels.append(tuple(map(gradation_coordinate, tokens)))
    if len(channels) != 4:
        raise ValueError("Expected four gradation channels")
    return channels


RAW_FIELDS = ("fix iso valid pattern correction ev delta interp chroma black white "
              "mean23 debayer alias blend avg disableAlias").split()


def valid_calibration(state, controls=None):
    # ReceiptApplier::rawFingerprint emits decimal integers except for the
    # floating-point EV adjustment. Validate every entry, even off sample.
    if not isinstance(state, str):
        return False
    fields = state.split(" ")
    if len(fields) != len(RAW_FIELDS):
        return False
    values = {}
    for key, field in zip(RAW_FIELDS, fields):
        name, _, token = field.partition("=")
        if key != name:
            return False
        if key == "ev":
            if (not re.fullmatch(r"-?[0-9]+(?:\.[0-9]+)?(?:e[+-]?[0-9]+)?", token)
                    or not math.isfinite(float(token))):
                return False
        elif (not re.fullmatch(r"(?:0|-?[1-9][0-9]{0,9})", token)
              or not -(2**31) <= int(token) < 2**31):
            return False
        else:
            values[key] = int(token)
    # The slider stores tenths. setMlvBlackLevel assigns to an integer RAWI field.
    if controls is not None:
        black = controls.get("raw_black")
        if (type(black) is not int or black < 0 or values["black"] != black // 10
                or values["white"] != controls.get("raw_white")
                or values["chroma"] != controls.get("chroma_smooth")):
            return False
    # The two labels read the same interpolation member. Flags and modes
    # are constrained by the Qt controls and the native RAW setters.
    flags = ("fix", "interp", "mean23", "alias", "blend", "avg", "disableAlias")
    return (all(values[k] in (0, 1) for k in flags)
            and values["interp"] == values["avg"]
            and values["iso"] in (0, 1, 2) and values["valid"] in (0, 1, 2)
            and -4 <= values["pattern"] <= 4 and -2 <= values["correction"] <= 2
            and 0 <= values["chroma"] <= 3 and 0 <= values["debayer"] <= 8
            and 0 <= values["black"] < values["white"] <= 65535)


def batch_records(log, stem, source_name, dark_frame):
    # FILE, progress and DONE repeat the input path or basename verbatim.
    # A physical LF in one of them can introduce a false record marker.
    # JSON strings never contain literal LFs. NUL cannot be a filename byte.
    if "\0" in log:
        raise ValueError("Unexpected NUL in batch log")

    def protect(text, destination="", executable="", opened=""):
        if "\n" in executable:
            field = " ffmpeg=" + executable
            text = text.replace(field, field.replace("\n", "\0"))
        if "\n" in destination:
            text = text.replace(destination, destination.replace("\n", "\0"))
        # Only protect a known path or a native basename field. The stem
        # itself can be a single LF, which would erase every log delimiter.
        if "\n" in source_name:
            path = source_name.rsplit(".", 1)[0] + "."
            text = text.replace(path, path.replace("\n", "\0"))
        # load_all_chunks prints to stdout directly, bypassing BatchLogger.
        # Only protect the native File diagnostic, including split .M00 etc.
        for name in (opened, dark_frame):
            if "\n" in name and name.lower().endswith(".mlv"):
                path = "File " + name[:-2]
                text = text.replace(path, path.replace("\n", "\0"))
        # darkframe.c also prints the calibration path on a separate
        # line. Protect just that field and leave any real FAIL intact.
        if "\n" in dark_frame:
            text = re.sub(r"(?m)(^DF: [^\n]*:\n\n|^DF: could not read frame: )"
                          + re.escape(dark_frame) + r"(?=\n|$)",
                          lambda match: match[1] + dark_frame.replace("\n", "\0"), text)
        if "\n" in stem:
            masked = stem.replace("\n", "\0")
            for kind in ("FILE", "MAX_FRAMES", "RENDER_AUDIO_DROPPED", "RENDER_START",
                         "RENDER_PROGRESS", "RENDER_VERIFIED", "DONE", "DEBAYER_ADVISOR"):
                marker = "[BATCH] " + kind + " "
                text = text.replace(marker + stem + " ", marker + masked + " ")
            text = text.replace("/" + stem + ".", "/" + masked + ".")
        return text

    # JSON escapes embedded line feeds. Use the exact copies in the final
    # evidence object to frame the human records, including multiline paths.
    prefix = "[BATCH] LOOK_ASSIST render "
    parts = protect(log).split("\n")
    tail = next((row for row in reversed(parts) if row.startswith(prefix)), None)
    if tail is None:
        raise ValueError("Missing export record")
    export = load_record(tail[len(prefix):])
    records = {"[BATCH] RENDER_START ": export.get("start_record"),
               "[BATCH] RENDER_VERIFIED ": export.get("verified_record")}
    if any(not isinstance(value, str) or not value.startswith(marker + stem + " ")
           for marker, value in records.items()):
        raise ValueError("Invalid export record copies")
    destination = export.get("output")
    if not isinstance(destination, str) or not destination.strip() or "\0" in destination:
        raise ValueError("Invalid destination")
    # Older captures did not duplicate the resolved executable in JSON.
    executable = export.get("ffmpeg_executable", "")
    if "ffmpeg_executable" in export and (
            not isinstance(executable, str) or not executable or "\0" in executable):
        raise ValueError("Invalid FFmpeg executable")
    # The decoder prints the argument as supplied, which can be relative
    # even though the profile and input_clip fields are absolute.
    opened = export.get("open_path", source_name)
    if not isinstance(opened, str) or not opened or "\0" in opened:
        raise ValueError("Invalid decoder path")
    log = protect(log, destination, executable, opened)
    records = {marker: protect(value, destination, executable) for marker, value in records.items()}
    lines = []
    offset = 0
    while offset < len(log):
        # Never use a stripped or newline-normalized copy for matching.
        expected = next((s for marker, s in records.items() if log.startswith(marker, offset)), None)
        if expected is not None:
            if not log.startswith(expected, offset):
                raise ValueError("Original record disagrees with export")
            end = offset + len(expected)
            if end < len(log) and not log.startswith(("\r\n", "\n"), end):
                raise ValueError("Trailing data in original record")
            lines.append(expected)
        else:
            end = log.find("\n", offset)
            if end == -1:
                end = len(log)
            lines.append(log[offset:end].removesuffix("\r"))
        offset = end + (2 if log.startswith("\r\n", end) else 1)
    # New evidence stdout frames every multiline write at BatchLogger::out,
    # including optional RECEIPT and verbose command records. Unwrap only
    # after splitting physical lines. Never re-split decoded path contents.
    marker = "[BATCH] LOOK_ASSIST multiline "
    for i, line in enumerate(lines):
        if line.startswith(marker):
            payload = load_record(line[len(marker):])
            if (not isinstance(payload, list) or len(payload) != 1
                    or not isinstance(payload[0], str) or "\n" not in payload[0] or "\0" in payload[0]):
                raise ValueError("Invalid multiline record")
            lines[i] = payload[0]

    order = ("[BATCH] START ", "[BATCH] FILE ", "[BATCH] MAX_FRAMES ",
             "[BATCH] LOOK_ASSIST controls ", *records, prefix, "[BATCH] DONE ", "[BATCH] COMPLETE ")
    events = tuple(marker for line in lines for marker in (*order, "[BATCH] FAIL ", "[BATCH] ERROR:")
                   if line.startswith(marker))
    if events not in (order, order[:2] + order[3:]):
        raise ValueError("Expected one complete successful export in order")
    return [line.replace("\0", "\n") for line in lines], export


def verify_geometry(export, gui_x, gui_y, source, output, codec, scaled):
    # The settled GUI receipt stores the actual combo factors, not the
    # preview's equivalent 3x horizontal stretch for a 1/3 vertical squeeze.
    x, y = export.get("stretch_x"), export.get("stretch_y")
    if (type(x) not in (int, float) or type(y) not in (int, float)
            or x not in (1, 1.25, 1.3333, 1.5, 1.6667, 1.75, 1.8, 2)
            or y not in (1, 1.6667, 3, 0.3333)
            or gui_x != format(x, "g") or gui_y != format(y, "g")):
        raise ValueError("GUI and export stretch factors disagree")
    width, height = export.get("resize_width"), export.get("resize_height")
    if (any(type(v) is not int or not 0 <= v <= 0x7fffffff for v in (width, height))
            or (not width and height)):
        raise ValueError("Invalid resize request")
    # Match BatchRenderedVideoPlan before codec alignment. Width zero
    # means no resize. A supplied width with height zero locks the aspect.
    resized = bool(width)
    if not resized:
        width = int(source[0] * (x * 3 if y == 0.3333 else x))
        height = int(source[1] * (1 if y == 0.3333 else y))
    elif not height:
        height = int(width / source[0] / x * y * source[1] + 0.5)
    if width <= 0 or height <= 0:
        raise ValueError("Invalid stretched dimensions")
    align = codec in ("h264", "hevc") and (width % 2 or height % 2)
    if align:
        width += width % 2
        height += height % 2
    if output != (width, height) or scaled != bool(resized or x != 1 or y != 1 or align):
        raise ValueError("Output does not match GUI stretch and batch resize")


def verify(metadata, log, reports, rendered_file):
    for flag in ("enabled", "diagnostics_valid", "settle_smoke_ran", "settle_smoke_stable"):
        if metadata["look_assist_" + flag] is not True:
            raise ValueError(f"Invalid GUI probe ({flag})")
    # Path equality on Windows folds case even for a case-sensitive folder.
    source_name = metadata["input_clip"]
    posix = source_name.startswith("/") and not source_name.startswith("//")

    def source_path(name):
        return name if posix else name.replace("\\", "/")

    clip_text = source_path(source_name)
    clip = PurePosixPath(clip_text) if posix else PureWindowsPath(clip_text)
    if not clip.is_absolute():
        raise ValueError("Expected an absolute source path")
    # QFileInfo::completeBaseName removes even a leading extension dot.
    stem = clip.name.rsplit(".", 1)[0]
    receipt = ET.fromstring(metadata["look_assist_receipt_xml"])
    lines, export = batch_records(log, stem, source_name, receipt.findtext("darkFrameFileName") or "")
    rendered = [line for line in lines if line.startswith("[BATCH] RENDER_VERIFIED ")]
    match = (re.match(r"\[BATCH\] RENDER_VERIFIED " + re.escape(stem)
                      + r" decoded_frames=([1-9][0-9]*) decoded_duration=([0-9]+(?:\.[0-9]+)?) decoded_frame_bytes=([1-9][0-9]*)"
                      + r" dimensions=([1-9][0-9]*)x([1-9][0-9]*) bytes=([1-9][0-9]*) container_probe=(.+)"
                      + r" probe_source=(\S+) codec=(\S+) container=(\S+) sar=(\S+) dar=(\S+)\Z",
                      rendered[0], re.DOTALL)
             if len(rendered) == 1 else None)
    if not match:
        raise ValueError(f"No verified batch export for {clip.name}")
    marker = "[BATCH] LOOK_ASSIST controls "
    rows = [load_record(line.split(marker, 1)[1]) for line in lines if line.startswith(marker)]
    if len(rows) != 1:
        raise ValueError(f"Expected one batch decision, got {len(rows)}")
    batch = rows[0]
    if source_path(batch.get("input_clip", "")) != clip_text:
        raise ValueError("Wrong clip in batch controls")
    if (not re.fullmatch("[0-9a-f]{32}", batch.get("run_id", ""))
            or export.get("run_id") != batch["run_id"] or export.get("verified_record") != rendered[0]
            or export.get("input_clip") != batch["input_clip"]
            or type(export.get("decoded_frames")) is not int or export["decoded_frames"] != int(match[1])
            or not isinstance(export.get("output"), str) or not export["output"].strip()
            or not re.fullmatch("[0-9a-f]{64}", export.get("sha256", ""))):
        raise ValueError("Wrong run, clip or output in export record")
    if rendered_file is None:
        raise ValueError("Missing rendered file")
    byte_count = 0
    digest = hashlib.sha256()
    with rendered_file.open("rb") as stream:
        for block in iter(lambda: stream.read(1024*1024), b""):
            byte_count += len(block)
            digest.update(block)
    if byte_count != int(match[6]) or digest.hexdigest() != export["sha256"]:
        raise ValueError("Rendered file differs from the verified export")
    first, last = export.get("first_frame"), export.get("last_frame")
    if (type(first) is not int or type(last) is not int or first < 0 or last >= 0x7fffffff
            or last - first + 1 != export["decoded_frames"]):
        raise ValueError("Invalid source frame range")
    rgb = export.get("rgb_sha256")
    if (not isinstance(rgb, list) or len(rgb) != export["decoded_frames"]
            or any(not isinstance(s, str) or not re.fullmatch("[0-9a-f]{64}", s) for s in rgb)):
        raise ValueError("Missing full-resolution RGB evidence")
    raw_frames = export.get("raw_frames")
    if (not isinstance(raw_frames, list) or len(raw_frames) != export["decoded_frames"]
            or any(not valid_calibration(state, batch) for state in raw_frames)):
        raise ValueError("Missing per-frame RAW calibration")
    source = metadata.get("look_assist_source_sha256")
    gradation = export.get("gradation_sha256")
    if (not isinstance(source, str) or not re.fullmatch("[0-9a-f]{64}", source)
            or source != batch.get("source_sha256") or source != export.get("source_sha256")
            or not isinstance(gradation, str) or not re.fullmatch("[0-9a-f]{64}", gradation)):
        raise ValueError("Missing or inconsistent source or gradation digest")
    starts = [line for line in lines if line.startswith("[BATCH] RENDER_START ")]
    interval = (re.match(r"\[BATCH\] RENDER_START " + re.escape(stem)
                         + r" codec=(h264|hevc|prores) container=(mp4|mov|matroska) source=([1-9][0-9]*)x([1-9][0-9]*) output=([1-9][0-9]*)x([1-9][0-9]*)"
                         + r" scaled=(true|false) fps=([0-9]+(?:\.[0-9]+)?(?:[eE][+-]?[0-9]{1,3})?) frames=([0-9]+) cutIn=([0-9]+) cutOut=([0-9]+) out=(.+)\Z",
                         starts[0], re.DOTALL) if len(starts) == 1 else None)
    if (not interval or starts[0] != export.get("start_record") or interval[12] != export["output"]
            or tuple(map(int, interval.groups()[8:11])) != (last-first+1, first+1, last+1)):
        raise ValueError("Render start disagrees with verified source frame range")
    # Mirror BatchRunner's probe rules. FFprobe lists aliases for the
    # same container. A byte count alone cannot confirm the axis order.
    probe, source_kind, codec, formats, sar, dar = match.groups()[6:]
    if (source_kind not in ("ffprobe-json", "ffmpeg-dump")
          or probe == "unavailable" or dar == "unchecked"
          or "unchecked" in formats.split(",")
          or codec != interval[1] or interval[2] not in formats.split(",")
          or sar not in ("unset", "1:1", "0:1", "1:1(implied)")):
        raise ValueError("Media probe disagrees with export plan")
    source_dims = int(interval[3]), int(interval[4])
    output_dims = int(interval[5]), int(interval[6])
    if max(*source_dims, *output_dims) > 0x7fffffff:
        raise ValueError("Geometry outside native integer range")
    if dar not in ("unset", "unchecked"):
        ratio = re.fullmatch(r"([1-9][0-9]*):([1-9][0-9]*)", dar)
        if not ratio or int(ratio[1]) * output_dims[1] != int(ratio[2]) * output_dims[0]:
            raise ValueError("Display aspect disagrees with square-pixel output")
    if ((int(match[4]), int(match[5])) != output_dims
            or int(match[3]) > 0x7fffffffffffffff
            or int(match[3]) != output_dims[0] * output_dims[1] * 3
            or (interval[7] == "false" and source_dims != output_dims)
            or Decimal(interval[8]) <= 0 or Decimal(match[2]) <= 0):
        raise ValueError("Render geometry or decoded size disagrees with the export")
    # The producer allows one frame of timing error. Account for the
    # printed duration (3 decimals) and Qt's 6 significant digits for fps.
    fps, seconds = Decimal(interval[8]), Decimal(match[2])
    fps_rounding = Decimal(5).scaleb(fps.adjusted() - 6)
    if abs(fps * seconds - export["decoded_frames"]) > (
            1 + fps * Decimal("0.0005") + (seconds + Decimal("0.0005")) * fps_rounding):
        raise ValueError("Decoded duration disagrees with frame count and rate")
    caps = [line for line in lines if line.startswith("[BATCH] MAX_FRAMES ")]
    if caps:
        bounds = (re.fullmatch(r"\[BATCH\] MAX_FRAMES " + re.escape(stem)
                               + r" max=([0-9]+) cutIn=([0-9]+) cutOut=([0-9]+) originalCutOut=([0-9]+)",
                               caps[0]) if len(caps) == 1 else None)
        if (not bounds or tuple(map(int, bounds.groups()[:3])) != (last-first+1, first+1, last+1)
                or int(bounds[4]) <= last+1):
            raise ValueError("Contradictory source frame range")
    def job_line(kind):
        return next(line for line in lines if line.startswith("[BATCH] " + kind + " "))

    # The outer START uses the command-line names. RENDER_START uses
    # FFmpeg's codec and container names and an absolute output path.
    path_type = PurePosixPath if posix else PureWindowsPath
    cwd = export.get("working_directory")
    if "working_directory" in export and (
            not isinstance(cwd, str) or "\0" in cwd or not path_type(cwd).is_absolute()):
        raise ValueError("Invalid batch working directory")

    def same_argument(arg, absolute):
        # An unqualified name or a shared suffix cannot establish identity.
        # Resolve the decoder and both START arguments from the recorded
        # batch directory, never from the verifier's current directory.
        value = source_path(arg)
        goal = source_path(absolute)
        if not value or "\0" in value:
            return False
        if value == goal:
            return True
        path = path_type(value)
        # Keep the drive or UNC share rooted when parents run past it.
        # Compare the resulting spelling without folding case.
        if not path.is_absolute():
            if not cwd or path.drive or path.root:
                return False
            base = source_path(cwd)
            value = posixpath.join(base, value) if posix else ntpath.join(base, value)
        normalized = posixpath.normpath(value) if posix else ntpath.normpath(value)
        return source_path(normalized) == goal

    def matches_invocation(line):
        codec_name = "h265" if interval[1] == "hevc" else interval[1]
        container_name = "mkv" if interval[2] == "matroska" else interval[2]
        suffix = (f" export-format=rendered-video rendered-codec={codec_name}"
                  f" rendered-container={container_name} ffmpeg=")
        prefix = "[BATCH] START input="
        if not line.startswith(prefix):
            return False
        # A filename can contain either of the field separators.
        for boundary in re.finditer(re.escape(suffix), line):
            executable = line[boundary.end():]
            if not executable or export.get("ffmpeg_executable", executable) != executable:
                continue
            paths = line[len(prefix):boundary.start()]
            for sep in re.finditer(" output=", paths):
                if (same_argument(paths[:sep.start()], clip_text)
                        and same_argument(paths[sep.end():], export["output"])):
                    return True
        return False

    if (not same_argument(export.get("open_path", source_name), clip_text)
            or not matches_invocation(job_line("START"))):
        raise ValueError("Batch invocation disagrees with the single-file export")
    file_record = re.fullmatch(r"\[BATCH\] FILE " + re.escape(stem) + r" frames=([1-9][0-9]*)",
                               job_line("FILE"))
    done = re.fullmatch(r"\[BATCH\] DONE " + re.escape(stem)
                        + r" exported=([1-9][0-9]*) skipped=0 elapsed=[0-9]+[.][0-9]", job_line("DONE"))
    complete = re.fullmatch(r"\[BATCH\] COMPLETE files=1 succeeded=1 failed=0 total_elapsed=[0-9]+[.][0-9]",
                            job_line("COMPLETE"))
    original_end = int(bounds[4]) if caps else last + 1
    if (not file_record or not original_end <= int(file_record[1]) <= 0x7fffffff
            or not done or int(done[1]) != export["decoded_frames"] or not complete):
        raise ValueError("Missing or contradictory batch completion")
    # The native reader matches local names. Accept only the flat, unqualified
    # XML written by this profile so another element cannot shadow a slider.
    if (receipt.tag != "receipt" or receipt.attrib != {"version": "4"}
            or len({node.tag for node in receipt}) != len(receipt)
            or any("}" in node.tag or node.attrib or len(node) for node in receipt)):
        raise ValueError("Expected a flat receipt without namespaces")

    def scalar(tag):
        nodes = receipt.findall(tag)
        if len(nodes) != 1 or len(nodes[0]):
            raise ValueError(f"Missing, repeated or nested receipt field {tag}")
        return nodes[0].text or ""

    verify_geometry(export, scalar("stretchFactorX"), scalar("stretchFactorY"),
                    source_dims, output_dims, interval[1], interval[7] == "true")

    # A max-frames export truncates the tail only. Match the original GUI cut
    # against the uncapped interval, not just the individual sampled frames.
    if scalar("cutIn") != str(first + 1) or scalar("cutOut") != str(original_end):
        raise ValueError("GUI cut differs from the batch export interval")

    if gradation_channels(scalar("gradationCurve")) != gradation_channels(batch.get("gradation")):
        raise ValueError("Receipt gradation differs from batch")
    # The GUI omits an empty keyframe list even in dynamic mode.
    curve = scalar("lookAssistKeyframes") if receipt.findall("lookAssistKeyframes") else ""
    if scalar("lookAssistEnabled") != "1":
        raise ValueError("Look Assist must be enabled in the GUI receipt")
    # Version 4 omits the switch and all keys in Static mode.
    dynamic = scalar("lookAssistDynamic") if receipt.findall("lookAssistDynamic") else "0"
    if (curve != batch["curve"] or dynamic not in ("0", "1")
            or batch.get("dynamic_enabled") is not (dynamic == "1")
            or (curve and (dynamic != "1" or batch.get("fallback") is not False))
            or export.get("dynamic_active") is not (keyframe_count(curve) >= 2)):
        raise ValueError("Receipt keyframes disagree with batch")
    if (type(batch["analysis_frame"]) is not int or batch["analysis_frame"] != first
            or type(batch["fallback"]) is not bool or not isinstance(batch["scene"], str)
            or not batch["scene"].strip()):
        raise ValueError("Invalid batch decision")
    for name in FIELDS:
        gui = metadata["look_assist_" + name]
        if type(gui) is not type(batch[name]) or gui != batch[name]:
            raise ValueError(f"{name} differs, GUI {gui!r}, batch {batch[name]!r}")
        if name in SLIDERS:
            tag = {"raw_black": "rawBlack", "raw_white": "rawWhite",
                   "chroma_smooth": "chromaSmooth"}.get(name, name)
            if type(gui) is not int or scalar(tag) != str(gui):
                raise ValueError(f"GUI receipt differs from slider {name}")
    verify_applied_grade(export.get("grade"), batch)
    reports = list(reports)
    if not reports:
        raise ValueError("Missing frame comparison")
    xml = metadata["look_assist_receipt_xml"].replace("\r\n", "\n")
    expected = hashlib.sha256(xml.encode("utf-8")).hexdigest()
    frames = []
    for report in reports:
        frame = report["frame"]
        if type(frame) is not int or not first <= frame <= last or frame in frames:
            raise ValueError("Invalid or repeated frame index")
        if (report.get("dynamicExport") is not export["dynamic_active"]
                or report.get("exportRgbSha256") != rgb[frame - first]):
            raise ValueError("Batch and GUI export pixels differ")
        if report.get("guiGrade") != export.get("grade") or report.get("guiRaw") != raw_frames[frame - first]:
            raise ValueError("Verified export used different grade or RAW settings")
        if (report.get("sourceSha256") != source or report.get("headlessSourceSha256") != source
                or report.get("guiGradationSha256") != gradation
                or report.get("headlessGradationSha256") != gradation):
            raise ValueError("Frame source or installed gradation differs from batch")
        if report.get("receiptSha256") != expected:
            raise ValueError("Frame report is for a different receipt")
        if source_path(report["clip"]) != clip_text:
            raise ValueError("Wrong clip in frame report")
        if (report.get("schema") != "mlvapp.receipt-parity/1"
                or report.get("headlessUnsupported") != ""
                or report.get("guiDecoded") is not True or report.get("headlessDecoded") is not True
                or any(not isinstance(report.get("gui"+key), str) or not report["gui"+key].strip()
                       or report["gui"+key] != report.get("headless"+key) for key in ("Grade", "RawBefore", "Raw"))
                or not valid_calibration(report.get("guiRawBefore"))
                or report["pass"] is not True or report["gradeFingerprintsMatch"] is not True
                or any(type(report[k]) is not int or report[k] != 0
                       for k in ("mismatchedSamples", "maxAbsDiff"))
                or report.get("hasSignal") is not True or report.get("sameGeometry") is not True
                or any(type(report[k]) is not int or report[k] <= 0
                       for k in ("samples", "width", "height"))
                or (report["width"], report["height"]) != source_dims
                or report["samples"] != report["width"] * report["height"] * 3):
            raise ValueError(f"Failed or repeated comparison for frame {frame}")
        frames.append(frame)
    return {"controls": batch, "export": export, "frames": frames, "samples": sum(r["samples"] for r in reports)}


def read_batch_log(path):
    # Preserve literal carriage returns inside POSIX names. verify handles CRLF.
    return path.read_bytes().decode("utf-8", errors="replace")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", type=Path)
    parser.add_argument("batch_log", type=Path)
    parser.add_argument("--rendered", type=Path, required=True, help="Rendered file to check by SHA-256")
    parser.add_argument("reports", type=Path, nargs="+")
    args = parser.parse_args()
    print(json.dumps(verify(load_record(args.profile.read_bytes())["metadata"],
                            read_batch_log(args.batch_log),
                            [load_record(p.read_bytes()) for p in args.reports], args.rendered)))
