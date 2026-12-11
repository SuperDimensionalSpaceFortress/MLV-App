"""Turn the venue window captures into the crops the guide uses.

Usage: python crop_assets.py <capture-dir>

The captures are PrintWindow grabs of the real app (master c72a247b1, package G:\\MLVApp-builds\\20261202-master-c72a247b)
made on Ultra-Magnus by tools/venue/step-shots.ps1: a 2560x1440 window at 150 % display scaling, Full res playback.
The window title bar (which carries a file path) is always cropped away. MLVApp never runs on PC-MINI3.
"""
import pathlib
import shutil
import sys

from PIL import Image, ImageDraw, ImageFont

A = pathlib.Path(__file__).resolve().parents[1] / "assets"
REPO = pathlib.Path(__file__).resolve().parents[2]
CAP = pathlib.Path(sys.argv[1])

WINDOW = (11, 46, 2549, 1434)      # menu bar to status bar, no title bar, no 1 px frame
VIEWER = (281, 305, 2216, 1113)    # the picture inside the viewer (letterbox removed)
PANEL = (1500, 130, 2549, 1434)    # right part of the viewer plus the Edit dock


MAX_W = 1800  # about 250 dpi across the widest figure on a Letter page


def save(im, dst):
    if im.width > MAX_W:
        im = im.resize((MAX_W, round(im.height * MAX_W / im.width)), Image.LANCZOS)
    im.save(A / dst, optimize=True)
    print(dst, im.size)


def crop(src, dst, box):
    save(Image.open(CAP / src).convert("RGB").crop(box), dst)


crop("s01-ungraded.png", "app-ungraded.png", WINDOW)
crop("s08-graded.png", "app-graded.png", WINDOW)
crop("s08-graded.png", "detail-grade-panel.png", PANEL)
crop("s07-ungraded-panel.png", "viewer-before.png", VIEWER)
crop("s08-graded.png", "viewer-after.png", VIEWER)
# Dialogs at 150 % scaling: drop the 45 px title bar and the frame.
for src, dst in (("s04-dialog-clipinfo.png", "dialog-clipinfo.png"), ("s05-dialog-export.png", "dialog-export.png")):
    im = Image.open(CAP / src).convert("RGB")
    save(im.crop((8, 45, im.width - 8, im.height - 8)), dst)

# Dual ISO split: the same frame with Dual ISO Off (left half) and On (right half), divider and labels.
off = Image.open(CAP / "s02-dualiso-off.png").convert("RGB").crop(VIEWER)
on = Image.open(CAP / "s03-dualiso-on.png").convert("RGB").crop(VIEWER)
half = off.width // 2
split = on.copy()
split.paste(off.crop((0, 0, half, off.height)), (0, 0))
d = ImageDraw.Draw(split)
d.rectangle((half - 2, 0, half + 2, split.height), fill=(240, 160, 48))
try:
    font = ImageFont.truetype("bahnschrift.ttf", 44)
except OSError:
    font = ImageFont.load_default()
for x, label in ((28, "Dual ISO Off"), (half + 28, "Dual ISO On")):
    box = d.textbbox((x, 24), label, font=font)
    d.rounded_rectangle((box[0] - 14, box[1] - 10, box[2] + 14, box[3] + 10), radius=10, fill=(15, 17, 21))
    d.text((x, 24), label, font=font, fill=(255, 255, 255))
save(split.crop((0, 0, split.width, 600)), "dualiso-split.png")


# In-app help image shipped in the repo (upstream UI, macOS styling).
shutil.copy2(REPO / "platform" / "qt" / "help" / "gradient.png", A / "help-gradient.png")
print("help-gradient.png copied")
