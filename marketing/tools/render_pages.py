"""Render each PDF page to PNG and write a contact sheet, for visual review.

Usage: python render_pages.py <pdf> <outdir>   (needs pypdfium2 and Pillow)
"""
import pathlib
import sys

import pypdfium2 as pdfium
from PIL import Image

pdf_path, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
out.mkdir(parents=True, exist_ok=True)
doc = pdfium.PdfDocument(str(pdf_path))
pages = []
for i in range(len(doc)):
    page = doc[i]
    w, h = page.get_size()
    img = page.render(scale=110 / 72).to_pil()
    img.save(out / f"page-{i + 1:02d}.png")
    pages.append(img)
    print(f"page {i + 1}: {w / 72:.2f}x{h / 72:.2f} in")
print("pages:", len(doc))

# contact sheet, 4 per row
tw = 300
th = int(pages[0].height * tw / pages[0].width)
cols = 4
rows = (len(pages) + cols - 1) // cols
sheet = Image.new("RGB", (cols * (tw + 12) + 12, rows * (th + 12) + 12), (90, 90, 90))
for i, p in enumerate(pages):
    t = p.resize((tw, th))
    sheet.paste(t, (12 + (i % cols) * (tw + 12), 12 + (i // cols) * (th + 12)))
sheet.save(out / "contact-sheet.png")
