"""Turn the raw window captures in marketing/assets into the crops the guide uses.

The raw captures are PrintWindow grabs of the real app (master c72a247b1) at 1936x1048.
The window title bar (which carries a local file path) is always cropped away.
"""
import pathlib
import shutil

from PIL import Image

A = pathlib.Path(__file__).resolve().parents[1] / "assets"
REPO = pathlib.Path(__file__).resolve().parents[2]

def crop(src, dst, box):
    im = Image.open(A / src)
    im.crop(box).save(A / dst, optimize=True)
    print(dst, im.crop(box).size)

# Full window minus title bar and the 8 px invisible frame.
crop("raw-03.png", "app-ungraded.png", (8, 30, 1928, 1040))
crop("raw-04-graded.png", "app-graded.png", (8, 30, 1928, 1040))
# Viewer + edit panel detail (graded).
crop("raw-04-graded.png", "detail-grade-panel.png", (1100, 90, 1928, 1040))
# Viewer only, before / after, same rectangle.
crop("raw-03.png", "viewer-before.png", (188, 200, 1706, 834))
crop("raw-04-graded.png", "viewer-after.png", (188, 200, 1706, 834))
# Dialogs: drop their title bars.
crop("raw-export.png", "dialog-export.png", (0, 30, 490, 355))
crop("raw-clipinfo.png", "dialog-clipinfo.png", (0, 30, 415, 550))
# In-app help image shipped in the repo (upstream UI, macOS styling).
shutil.copy2(REPO / "platform" / "qt" / "help" / "gradient.png", A / "help-gradient.png")
print("help-gradient.png copied")
