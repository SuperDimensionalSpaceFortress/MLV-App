"""Compare settled GUI controls and independently computed batch controls.

Set MLVAPP_PROFILE_LOOK_ASSIST_RECEIPT=1 for the GUI settle exercise and
the batch render. Supply the profile JSON, batch stdout and one or more
--receipt-parity reports for the profile's look_assist_receipt_xml.
"""
import argparse
import hashlib
import json
from pathlib import Path
import xml.etree.ElementTree as ET


SLIDERS = ("exposure", "contrast", "pivot", "temperature", "tint", "vibrance",
           "shadows", "highlights", "raw_black", "raw_white", "chroma_smooth")
FIELDS = SLIDERS + ("analysis_frame", "scene", "curve", "fallback")


def verify(metadata, log, reports):
    for flag in ("enabled", "diagnostics_valid", "settle_smoke_ran", "settle_smoke_stable"):
        if metadata["look_assist_" + flag] is not True:
            raise ValueError(f"Invalid GUI probe ({flag})")
    clip = Path(metadata["input_clip"].replace("\\", "/"))
    if f"[BATCH] RENDER_VERIFIED {clip.stem} decoded_frames=" not in log:
        raise ValueError(f"No verified batch export for {clip.name}")
    marker = "[BATCH] LOOK_ASSIST controls "
    rows = [json.loads(line.split(marker, 1)[1]) for line in log.splitlines() if marker in line]
    if len(rows) != 1:
        raise ValueError(f"Expected one batch decision, got {len(rows)}")
    batch = rows[0]
    receipt = ET.fromstring(metadata["look_assist_receipt_xml"])
    for name in FIELDS:
        gui = metadata["look_assist_" + name]
        if gui != batch[name]:
            raise ValueError(f"{name} differs, GUI {gui!r}, batch {batch[name]!r}")
        if name in SLIDERS:
            tag = {"raw_black": "rawBlack", "raw_white": "rawWhite",
                   "chroma_smooth": "chromaSmooth"}.get(name, name)
            if int(receipt.findtext(tag)) != gui:
                raise ValueError(f"GUI receipt differs from slider {name}")
    if not reports:
        raise ValueError("Missing frame comparison")
    xml = metadata["look_assist_receipt_xml"].replace("\r\n", "\n")
    expected = hashlib.sha256(xml.encode("utf-8")).hexdigest()
    frames = []
    for report in reports:
        frame = report["frame"]
        if report.get("receiptSha256") != expected:
            raise ValueError("Frame report is for a different receipt")
        if Path(report["clip"].replace("\\", "/")) != clip:
            raise ValueError("Wrong clip in frame report")
        if (not report["pass"] or not report["gradeFingerprintsMatch"]
                or report["mismatchedSamples"] or report["maxAbsDiff"]
                or report["samples"] <= 0 or frame in frames):
            raise ValueError(f"Failed or repeated comparison for frame {frame}")
        frames.append(frame)
    return {"controls": batch, "frames": frames, "samples": sum(r["samples"] for r in reports)}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", type=Path)
    parser.add_argument("batch_log", type=Path)
    parser.add_argument("reports", type=Path, nargs="+")
    args = parser.parse_args()
    print(json.dumps(verify(json.loads(args.profile.read_bytes())["metadata"],
                            args.batch_log.read_text(encoding="utf-8", errors="replace"),
                            [json.loads(p.read_bytes()) for p in args.reports])))
