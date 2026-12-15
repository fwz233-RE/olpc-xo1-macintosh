CC      ?= gcc
CFLAGS  ?= -O2 -march=geode -mno-sse -mno-sse2 -Wall
EMUFLAGS ?= -O3 -fomit-frame-pointer -march=geode -mno-sse -mno-sse2 -Wall
PREFIX  ?= /opt/mac

.PHONY: all clean install

all: xo1d xo1-emu

xo1d: src/xo1d.c src/xo1_shell.c src/xo1_shell.h src/xo1_font.h
	$(CC) $(CFLAGS) -I/usr/include/freetype2 -Isrc src/xo1d.c src/xo1_shell.c -o $@ -lX11 -lfreetype -lpng -lm

xo1-emu: src/xo1-emu.c
	$(CC) $(EMUFLAGS) src/xo1-emu.c -o $@ -lX11 -lXext -lasound -ldl

install: all
	install -d $(PREFIX)/cores $(PREFIX)/roms/saves $(PREFIX)/roms/bios $(PREFIX)/screenshots $(PREFIX)/photos $(PREFIX)/disks
	install -m 755 xo1d $(PREFIX)/xo1d
	install -m 755 xo1-emu $(PREFIX)/xo1-emu
	install -m 755 tools/shots-share.py $(PREFIX)/shots-share.py
	install -m 755 tools/wifi-ctl.py $(PREFIX)/wifi-ctl.py
	install -m 755 tools/index-mac.py $(PREFIX)/index-mac.py
	install -m 755 scripts/start-mac.sh $(PREFIX)/start-mac.sh
	install -m 755 scripts/pack-photo.sh $(PREFIX)/pack-photo.sh
	install -m 755 scripts/exit-to-console.sh $(PREFIX)/exit-to-console.sh
	install -m 755 scripts/restore-all-disks.sh $(PREFIX)/restore-all-disks.sh
	install -m 644 config/asound.conf /etc/asound.conf
	install -m 644 systemd/macintosh.service /etc/systemd/system/macintosh.service
	install -m 644 systemd/xo1-console.service /etc/systemd/system/xo1-console.service
	systemctl daemon-reload

clean:
	rm -f xo1d xo1-emu
