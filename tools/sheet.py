"""Contact sheet of BMP screenshots. Usage: sheet.py OUT.png [--cols N] IN.bmp..."""
import os
import sys
from PIL import Image, ImageDraw

args = sys.argv[1:]
out = args.pop(0)
cols = 5
if args[0] == "--cols":
    cols = int(args[1])
    args = args[2:]
ims = [(os.path.splitext(os.path.basename(p))[0].replace("frame", ""), Image.open(p).convert("RGB")) for p in args]
if os.environ.get("HALF"):
    ims = [(n, i.resize((i.width // 2, i.height // 2), Image.BILINEAR)) for n, i in ims]
w, h = max(i.width for _, i in ims), max(i.height for _, i in ims)
sheet = Image.new("RGB", (cols * (w + 4), (len(ims) + cols - 1) // cols * (h + 14)), (60, 0, 60))
d = ImageDraw.Draw(sheet)
for n, (name, im) in enumerate(ims):
    x, y = n % cols * (w + 4), n // cols * (h + 14)
    d.text((x + 2, y), name, fill=(255, 255, 0))
    sheet.paste(im, (x, y + 12))
sheet.save(out)
