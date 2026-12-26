#!/usr/bin/env python3
"""Compare a matched Look Assist frame against a local reference. Requires Pillow.

Use two opaque display PNGs of the same frame with the same flavor and crop.
Boxes are left, top, right (exclusive), bottom (exclusive) in each original PNG.
When comparing an intentional lighting change, use a reference from that same instant.
"""
import argparse
from fractions import Fraction
import json
import sys


def region(image, box):
    if box is None:
        return image
    left, top, right, bottom = box
    if not (0 <= left < right <= image.width and 0 <= top < bottom <= image.height):
        raise ValueError("box is empty or outside the capture")
    return image.crop(box)


def measure(image, content=None, neutral=None):
    from PIL import ImageStat

    if image.format != "PNG" or image.mode not in ("RGB", "RGBA") or image.info.get("transparency") is not None:
        raise ValueError("expected a display RGB PNG")
    if image.mode == "RGBA" and image.getextrema()[3] != (255, 255):
        raise ValueError("transparent pixels in capture")
    frame = region(image, content).convert("RGB")
    # Rec. 709 coefficients on display code values, rounded to 8 bits.
    y = frame.convert("L", (0.2126, 0.7152, 0.0722, 0))
    hist = y.histogram()
    pixels = sum(hist)
    dark, bright = sum(hist[:10]), sum(hist[246:])
    luma_sum = sum(code * count for code, count in enumerate(hist))
    values = dict(aspect=frame.width / frame.height, mean=luma_sum / pixels,
                  dark=dark / pixels, bright=bright / pixels,
                  counts=dict(dark=dark, bright=bright, pixels=pixels, mean=luma_sum,
                              width=frame.width, height=frame.height))
    if neutral is not None:
        left, top = (content or (0, 0))[:2]
        patch = region(frame, (neutral[0] - left, neutral[1] - top,
                               neutral[2] - left, neutral[3] - top))
        stats = ImageStat.Stat(patch)
        values["rgb"] = stats.mean
        values["counts"].update(rgb_sum=list(map(int, stats.sum)), patch_pixels=patch.width * patch.height)
    return values


def _fraction(stats, key):
    # Compare the integer counts even when the two crops have different sizes.
    counts = stats.get("counts", {})
    if key == "aspect" and "width" in counts:
        return Fraction(counts["width"], counts["height"])
    if key in counts:
        return Fraction(counts[key], counts["pixels"])
    return Fraction(str(stats[key]))


def _neutral(stats):
    counts = stats.get("counts", {})
    if "rgb_sum" in counts:
        return [Fraction(total, counts["patch_pixels"]) for total in counts["rgb_sum"]]
    return [Fraction(str(code)) for code in stats["rgb"]]


def failures(reference, candidate):
    """Tripwires for a stable backlit shot, not a universal color target."""
    errors = []
    if abs(_fraction(candidate, "aspect") / _fraction(reference, "aspect") - 1) > Fraction(1, 100):
        errors.append("content aspect mismatch")
    if reference["mean"] < 10 or reference["mean"] > 245:
        errors.append("reference too dark or bright to judge")
    mean = _fraction(reference, "mean")
    if abs(_fraction(candidate, "mean") - mean) > mean / 5:
        errors.append("mean luma drift")
    if _fraction(candidate, "dark") - _fraction(reference, "dark") > Fraction(5, 100):
        errors.append("shadow loss")
    if _fraction(candidate, "bright") - _fraction(reference, "bright") > Fraction(1, 100):
        errors.append("highlight loss")
    if ("rgb" in reference) != ("rgb" in candidate):
        errors.append("neutral comparison requires both patches")
    elif "rgb" in reference:
        before, after = _neutral(reference), _neutral(candidate)
        if min(before) < 32 or max(before) > 235 or max(before) - min(before) > 12:
            errors.append("reference patch is not a usable neutral")
        if min(after) < 32 or max(after) > 235:
            errors.append("candidate patch too dark or bright")
        delta = [a - b for a, b in zip(after, before)]
        if max(delta) - min(delta) > 6:
            errors.append("neutral channel drift")
    return errors


def main(argv=None):
    from PIL import Image

    parser = argparse.ArgumentParser(description=__doc__)
    for arm in ("reference", "candidate"):
        parser.add_argument(arm)
        parser.add_argument("--" + arm + "-content", type=int, nargs=4)
        parser.add_argument("--" + arm + "-neutral", type=int, nargs=4)
    args = vars(parser.parse_args(argv))
    report = {}
    for arm in ("reference", "candidate"):
        with Image.open(args[arm]) as image:
            report[arm] = measure(image, args[arm + "_content"], args[arm + "_neutral"])
    report["failures"] = failures(**report)
    for arm in ("reference", "candidate"):
        del report[arm]["counts"]
    print(json.dumps(report, sort_keys=True))
    return int(bool(report["failures"]))


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ImportError, OSError, ValueError) as error:
        sys.exit(str(error))
