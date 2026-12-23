#!/usr/bin/env python3
"""Writes the X keymap of the built-in CardputerZero keyboard, and the matching
character table for zerodesk.c.

The tca8418 driver resolves the Sym layer itself and reports it on codes that
mean something else on a PC keyboard (Sym+N is code 92, '/'). Codes the keyboard
never sends carry the Vietnamese letters, so zerodesk can type what vnimed
composes. Usage: mkkeymap.py out.xkb out.h
"""
import sys, unicodedata

SYM = {26: '!', 27: '@', 39: '#', 40: '$', 41: '%', 43: '^', 51: '&', 52: '*', 53: '(', 94: ')',
       55: '~', 69: '`', 70: '_', 71: '-', 72: '+', 73: '=', 74: '[', 75: ']', 76: '{', 77: '}',
       79: ';', 80: ':', 81: "'", 82: '"', 83: '<', 85: '>', 86: '\\', 89: '|', 90: ',', 91: '.',
       92: '/', 93: '?'}
NAMED = {1: 'Escape', 14: 'BackSpace', 28: 'Return', 57: 'space', 102: 'Home', 103: 'Up',
         104: 'Prior', 105: 'Left', 106: 'Right', 107: 'End', 108: 'Down', 109: 'Next',
         110: 'Insert', 111: 'Delete', 87: 'F11', 88: 'F12', 99: 'Print', 113: 'XF86AudioMute',
         114: 'XF86AudioLowerVolume', 115: 'XF86AudioRaiseVolume', 138: 'Help',
         163: 'XF86AudioNext', 164: 'XF86AudioPlay', 165: 'XF86AudioPrev',
         224: 'XF86MonBrightnessDown', 225: 'XF86MonBrightnessUp'}
NAMED.update({59 + i: f'F{i + 1}' for i in range(10)})
MODS = {42: ('Shift_L', 'Shift'), 54: ('Shift_R', 'Shift'), 29: ('Control_L', 'Control'),
        97: ('Control_R', 'Control'), 56: ('Alt_L', 'Mod1'), 100: ('Alt_R', 'Mod1'),
        58: ('Caps_Lock', 'Lock'), 125: ('Super_L', 'Mod4')}
ROWS = {2: '1234567890', 16: 'qwertyuiop', 30: 'asdfghjkl', 44: 'zxcvbnm'}

def ks(ch):
    return 'U%04X' % ord(ch)

def vietnamese():
    out = []
    tones = ['', '\u0300', '\u0301', '\u0309', '\u0303', '\u0323']
    for base in 'aăâeêioôơuưy':
        for t in tones:
            c = unicodedata.normalize('NFC', base + t)
            if ord(c) > 127:
                out += [c, c.upper()]
    return out + ['đ', 'Đ']

keys, used = [], set()
def add(code, line):
    keys.append(line)
    used.add(code)

for c, ch in SYM.items():
    add(c, f'key <k{c}> {{ type="ONE_LEVEL", [ {ks(ch)} ] }};')
for c, n in NAMED.items():
    add(c, f'key <k{c}> {{ type="ONE_LEVEL", [ {n} ] }};')
add(15, 'key <k15> { type="TWO_LEVEL", [ Tab, ISO_Left_Tab ] };')
for c, (n, m) in MODS.items():
    add(c, f'key <k{c}> {{ type="ONE_LEVEL", [ {n} ] }};\n    modifier_map {m} {{ <k{c}> }};')
for start, row in ROWS.items():
    for i, ch in enumerate(row):
        if ch.isdigit():
            up = '!@#$%^&*()'[i]
            add(start + i, f'key <k{start + i}> {{ type="TWO_LEVEL", [ {ch}, {ks(up)} ] }};')
        else:
            add(start + i, f'key <k{start + i}> {{ type="ALPHABETIC", [ {ch}, {ch.upper()} ] }};')

free = [c for c in range(247, 0, -1) if c not in used]
vn = vietnamese()
assert len(vn) <= len(free), (len(vn), len(free))
table = []
for ch, c in zip(vn, free):
    add(c, f'key <k{c}> {{ type="ONE_LEVEL", [ {ks(ch)} ] }};')
    table.append((ord(ch), c + 8))

with open(sys.argv[1], 'w') as f:
    f.write('xkb_keymap "zerodesk" {\n  xkb_keycodes "zerodesk" {\n    minimum = 8;\n    maximum = 255;\n')
    f.write(''.join(f'    <k{c}> = {c + 8};\n' for c in sorted(used)))
    f.write('  };\n  xkb_types "zerodesk" { include "complete" };\n  xkb_compat "zerodesk" { include "complete" };\n')
    f.write('  xkb_symbols "zerodesk" {\n' + ''.join(f'    {k}\n' for k in keys) + '  };\n};\n')
with open(sys.argv[2], 'w') as f:
    f.write('/* made by tools/mkkeymap.py: character -> X keycode */\nstatic const unsigned short vnmap[][2] = {\n')
    f.write(''.join(f'    {{0x{u:04x}, {k}}},\n' for u, k in sorted(table)) + '};\n')
