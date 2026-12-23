#!/usr/bin/env python3
"""Type on the simulated built-in keyboard. ev.py STEP... where STEP is
CODE (tap), CODE+CODE (chord), hCODE:MS (hold) or wMS (wait)."""
import struct, sys, time
f = open('/tmp/zd.ev', 'wb', buffering=0)
def ev(c, v): f.write(struct.pack('qqHHi', 0, 0, 1, c, v) + struct.pack('qqHHi', 0, 0, 0, 0, 0))
for s in sys.argv[1:]:
    if s[0] == 'w': time.sleep(int(s[1:]) / 1000); continue
    ms = 40
    if s[0] == 'h': s, ms = s[1:].split(':')
    codes = [int(c) for c in s.split('+')]
    for c in codes: ev(c, 1)
    time.sleep(int(ms) / 1000)
    for c in reversed(codes): ev(c, 0)
    time.sleep(.04)
