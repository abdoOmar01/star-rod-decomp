"""Convert runtime BMP screenshots to PNG. Usage: bmp2png.py in.bmp out.png [scale]"""
import sys
from PIL import Image

im = Image.open(sys.argv[1]).convert("RGB")
s = int(sys.argv[3]) if len(sys.argv) > 3 else 1
if s != 1:
    im = im.resize((im.width * s, im.height * s), Image.NEAREST)
im.save(sys.argv[2])
