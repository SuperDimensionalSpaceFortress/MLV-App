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
import re
from pathlib import Path, PurePosixPath, PureWindowsPath
import xml.etree.ElementTree as ET


SLIDERS = ("exposure", "contrast", "pivot", "temperature", "tint", "vibrance",
           "shadows", "highlights", "raw_black", "raw_white", "chroma_smooth")
FIELDS = SLIDERS + ("analysis_frame", "scene", "curve", "fallback")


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


def gradation_channels(value):
    # Qt pads the exponent in the XML (1e-05) while the batch default uses
    # 1e-5. Preserve channel and point order and compare exact decimal values.
    if not isinstance(value, str):
        raise ValueError("Missing gradation")
    channels = []
    for channel in value.removesuffix("?").split("?"):
        tokens = channel.removesuffix(";").split(";")
        if (len(tokens) % 2 or any(not re.fullmatch(
                r"[+-]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?", n)
                for n in tokens)):
            raise ValueError("Invalid gradation coordinates")
        try:
            channels.append(tuple(map(Decimal, tokens)))
        except InvalidOperation as exc:
            raise ValueError("Invalid gradation number") from exc
    if len(channels) != 4:
        raise ValueError("Expected four gradation channels")
    return channels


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
    # U+0085 and U+2028 can occur inside filenames. Only LF and CRLF delimit log records.
    lines = log.replace("\r\n", "\n").split("\n")
    rendered = [line for line in lines if line.startswith("[BATCH] RENDER_VERIFIED ")]
    match = (re.match(r"\[BATCH\] RENDER_VERIFIED " + re.escape(clip.stem)
                      + r" decoded_frames=([1-9][0-9]*) decoded_duration=([0-9]+(?:\.[0-9]+)?) decoded_frame_bytes=([1-9][0-9]*)"
                      + r" dimensions=([1-9][0-9]*)x([1-9][0-9]*) bytes=([1-9][0-9]*) container_probe=.+"
                      + r" probe_source=\S+ codec=\S+ container=\S+ sar=\S+ dar=\S+$", rendered[0])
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
    prefix = "[BATCH] LOOK_ASSIST render "
    exports = [load_record(line[len(prefix):]) for line in lines if line.startswith(prefix)]
    if len(exports) != 1:
        raise ValueError("Expected a single export record")
    export = exports[0]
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
    if (type(first) is not int or type(last) is not int or first < 0
            or last - first + 1 != export["decoded_frames"]):
        raise ValueError("Invalid source frame range")
    rgb = export.get("rgb_sha256")
    if (not isinstance(rgb, list) or len(rgb) != export["decoded_frames"]
            or any(not isinstance(s, str) or not re.fullmatch("[0-9a-f]{64}", s) for s in rgb)):
        raise ValueError("Missing full-resolution RGB evidence")
    raw_frames = export.get("raw_frames")
    if (not isinstance(raw_frames, list) or len(raw_frames) != export["decoded_frames"]
            or any(not isinstance(state, str) or not state.strip() for state in raw_frames)):
        raise ValueError("Missing per-frame RAW calibration")
    source = metadata.get("look_assist_source_sha256")
    gradation = export.get("gradation_sha256")
    if (not isinstance(source, str) or not re.fullmatch("[0-9a-f]{64}", source)
            or source != batch.get("source_sha256") or source != export.get("source_sha256")
            or not isinstance(gradation, str) or not re.fullmatch("[0-9a-f]{64}", gradation)):
        raise ValueError("Missing or inconsistent source or gradation digest")
    starts = [line for line in lines if line.startswith("[BATCH] RENDER_START ")]
    interval = (re.match(r"\[BATCH\] RENDER_START " + re.escape(clip.stem)
                         + r" codec=\S+ container=\S+ source=([1-9][0-9]*)x([1-9][0-9]*) output=([1-9][0-9]*)x([1-9][0-9]*)"
                         + r" scaled=(true|false) fps=([0-9]+(?:\.[0-9]+)?) frames=([0-9]+) cutIn=([0-9]+) cutOut=([0-9]+) out=(.+)$",
                         starts[0]) if len(starts) == 1 else None)
    if (not interval or starts[0] != export.get("start_record") or interval[10] != export["output"]
            or lines.index(starts[0]) >= lines.index(rendered[0])
            or tuple(map(int, interval.groups()[6:9])) != (last-first+1, first+1, last+1)):
        raise ValueError("Render start disagrees with verified source frame range")
    source_dims = int(interval[1]), int(interval[2])
    output_dims = int(interval[3]), int(interval[4])
    if ((int(match[4]), int(match[5])) != output_dims
            or int(match[3]) != output_dims[0] * output_dims[1] * 3
            or (interval[5] == "false" and source_dims != output_dims)
            or Decimal(interval[6]) <= 0 or Decimal(match[2]) <= 0):
        raise ValueError("Render geometry or decoded size disagrees with the export")
    caps = [line for line in lines if line.startswith("[BATCH] MAX_FRAMES ")]
    if caps:
        bounds = (re.fullmatch(r"\[BATCH\] MAX_FRAMES " + re.escape(clip.stem)
                               + r" max=([0-9]+) cutIn=([0-9]+) cutOut=([0-9]+) originalCutOut=([0-9]+)",
                               caps[0]) if len(caps) == 1 else None)
        if (not bounds or tuple(map(int, bounds.groups()[:3])) != (last-first+1, first+1, last+1)
                or int(bounds[4]) <= last+1):
            raise ValueError("Contradictory source frame range")
    receipt = ET.fromstring(metadata["look_assist_receipt_xml"])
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

    # A max-frames export truncates the tail only. Match the original GUI cut
    # against the uncapped interval, not just the individual sampled frames.
    original_end = int(bounds[4]) if caps else last + 1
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
