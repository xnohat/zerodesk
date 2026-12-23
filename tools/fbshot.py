#!/usr/bin/env python3
"""LCD framebuffer to PNG, 2x: fbshot.py out.png [/dev/fb0]"""
import sys
from PIL import Image
d = open(sys.argv[2] if len(sys.argv) > 2 else '/dev/fb0', 'rb').read(108800)
Image.frombytes('RGB', (320, 170), d, 'raw', 'BGR;16').resize((640, 340), 0).save(sys.argv[1])
