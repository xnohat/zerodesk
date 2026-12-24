CC      ?= gcc
CFLAGS  ?= -Os -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -ffunction-sections -fdata-sections
VERSION  = 0.4.0
PKGS     = x11 xft xrandr xtst xi xdamage xfixes xext
APPDIR   = /usr/share/APPLaunch

all: zerodesk zdwin zdfb.so

zerodesk: src/zerodesk.c src/vnkeys.h src/vnmap.h src/vnime.c src/vnime.h src/clip.c src/clipx.c src/clip.h
	$(CC) $(CFLAGS) -DVERSION='"$(VERSION)"' $(shell pkg-config --cflags $(PKGS)) -Wl,--gc-sections -o $@ src/zerodesk.c src/vnime.c src/clip.c src/clipx.c $(shell pkg-config --libs $(PKGS))
	strip $@

zdwin: src/zdwin.c src/vnkeys.h src/vnmap.h
	$(CC) $(CFLAGS) -Wl,--gc-sections -o $@ src/zdwin.c -lX11 -lXext
	strip $@

zdfb.so: src/zdfb.c
	$(CC) $(CFLAGS) -fPIC -shared -o $@ src/zdfb.c
	strip $@

src/vnmap.h data/cardputer.xkb: tools/mkkeymap.py
	python3 tools/mkkeymap.py data/cardputer.xkb src/vnmap.h

install: all
	install -D -m 755 zerodesk $(DESTDIR)/usr/bin/zerodesk
	install -D -m 755 zdwin $(DESTDIR)/usr/lib/zerodesk/zdwin
	install -D -m 644 zdfb.so $(DESTDIR)/usr/lib/zerodesk/zdfb.so
	install -D -m 755 data/zerodesk-session $(DESTDIR)/usr/bin/zerodesk-session
	install -D -m 644 data/cardputer.xkb $(DESTDIR)/usr/share/zerodesk/cardputer.xkb
	install -D -m 644 data/xorg.conf $(DESTDIR)/etc/X11/zerodesk.conf
	install -D -m 644 assets/zerodesk.desktop $(DESTDIR)$(APPDIR)/applications/zerodesk.desktop
	install -D -m 644 assets/zerodesk.png $(DESTDIR)$(APPDIR)/share/images/zerodesk.png

# The launcher runs as a normal user and not on a console, so X needs the setuid
# wrapper of xserver-xorg-legacy; postinst allows it for non-console users.
deb: all
	rm -rf build/deb
	$(MAKE) install DESTDIR=build/deb
	install -d build/deb/DEBIAN
	install -m 755 data/postinst build/deb/DEBIAN/postinst
	echo /etc/X11/zerodesk.conf > build/deb/DEBIAN/conffiles
	printf 'Package: zerodesk\nVersion: $(VERSION)\nArchitecture: arm64\nMaintainer: zerodesk\nDepends: libc6, libx11-6, libxft2, libxrandr2, libxtst6, libxi6, libxdamage1, libxfixes3, libxext6, wireplumber, scrot, xserver-xorg-core, xserver-xorg-legacy, xserver-xorg-input-libinput, x11-xkb-utils, dbus-daemon, fonts-dejavu-core\nSection: x11\nPriority: optional\nDescription: Light desktop for the M5 CardputerZero\n Runs ordinary Linux applications full screen on the small LCD, with a\n keyboard mouse, and as floating windows on an external monitor.\n' > build/deb/DEBIAN/control
	dpkg-deb -Zgzip --build --root-owner-group build/deb zerodesk_$(VERSION)_arm64.deb

clean:
	rm -f zerodesk zdwin zdfb.so src/vnmap.h data/cardputer.xkb
	rm -rf build

.PHONY: all install deb clean
