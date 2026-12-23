#!/bin/bash
# Run zerodesk off-screen, away from the LCD and the real keyboard.
# usage: xvfb.sh small|pc WxH   (then: DISPLAY=:7 xdotool ... / scrot x.png)
#        xvfb.sh stop
mkdir -p /tmp/zdhome/.config; touch /tmp/zdhome/.config/zerodesk-guide-seen   # stay out of the real home
cd "$(dirname "$0")/.." || exit 1
pkill -x Xvfb; sleep 1.5
[ "$1" = stop ] && exit
export HOME=/tmp/zdhome DISPLAY=:7 ZD_MODE=$1 ZD_KEYMAP=$PWD/data/cardputer.xkb ZD_DEBUG=1 ZD_LIB=$PWD ZD_FB=/tmp/zd.fb ZD_EVENTS=/tmp/zd.ev ZD_EXT_EVENTS=/tmp/zd.ext
rm -f /tmp/zd.ev /tmp/zd.ext; mkfifo /tmp/zd.ev /tmp/zd.ext
truncate -s 108800 /tmp/zd.fb
Xvfb :7 -screen 0 "$2x16" -nolisten tcp >/tmp/zd-xvfb.log 2>&1 &
sleep 1.5
NO_AT_BRIDGE=1 setsid dbus-run-session -- ./zerodesk >/tmp/zd.log 2>&1 &
sleep 2
