"""Save a codex lane's final message verbatim as marketing/reviews/<lane>.md, with a provenance header.

Usage: python import_lane_review.py <lane> <run-dir>
Reads <run-dir>/<lane>-001.last.txt and <lane>-001.receipt.json (read only).
"""
import json
import pathlib
import sys

lane, run = sys.argv[1], pathlib.Path(sys.argv[2])
body = (run / f"{lane}-001.last.txt").read_text(encoding="utf-8")
receipt = json.loads((run / f"{lane}-001.receipt.json").read_text(encoding="utf-8-sig"))
model = receipt.get("resolvedModel", "unknown")
header = (
    f"<!-- Reviewer: {lane.title()} (codex lane via tools/coordination/Invoke-Lane.ps1 -Lane {lane}, "
    f"resolved model {model}, read-only, exit {receipt.get('exitCode')}), product champion. "
    "Reviewed draft 1. Saved verbatim from the lane's last message. -->\n\n"
)
out = pathlib.Path(__file__).resolve().parents[1] / "reviews" / f"{lane}.md"
out.write_text(header + body, encoding="utf-8")
print(out, len(body), "chars", model)
