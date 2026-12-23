#!/usr/bin/env python3
"""Stack screenshots into one image: sheet.py out.png in.png..."""
import sys
from PIL import Image
im = [Image.open(p).convert('RGB') for p in sys.argv[2:]]
o = Image.new('RGB', (max(i.width for i in im), sum(i.height + 6 for i in im)), 'red')
y = 0
for i in im:
    o.paste(i, (0, y)); y += i.height + 6
o.save(sys.argv[1])
