CC          ?= gcc
CFLAGS      ?= -O2 -march=geode -mno-sse -mno-sse2 -Wall
EMUFLAGS    ?= -O3 -fomit-frame-pointer -march=geode -mno-sse -mno-sse2 -Wall
PREFIX      ?= /opt/mac
QUICKJS_DIR ?= /tmp/quickjs

.PHONY: all clean install ascii

all: xo1d xo1-emu mac-voice-fx bili-player

xo1d: src/xo1d.c src/xo1_shell.c src/xo1_shell.h src/xo1_agent.c src/xo1_agent.h src/xo1_music.c src/xo1_music.h src/xo1_bili.c src/xo1_bili.h src/xo1_font.h src/xo1_shm.h
	$(CC) $(CFLAGS) -Wno-unused-parameter -I/usr/include/freetype2 -Isrc src/xo1d.c src/xo1_shell.c src/xo1_agent.c src/xo1_music.c src/xo1_bili.c -o $@ -lX11 -lXext -lfreetype -lpng -lm

xo1-emu: src/xo1-emu.c
	$(CC) $(EMUFLAGS) src/xo1-emu.c -o $@ -lX11 -lXext -lasound -ldl

mac-voice-fx: src/mac-voice-fx.c
	$(CC) $(CFLAGS) -ffast-math src/mac-voice-fx.c -o $@ -lm

bili-player: src/bili-player.c
	$(CC) $(CFLAGS) src/bili-player.c -o $@ -lavformat -lavcodec -lswresample -lavutil -lasound -lpthread -lm

# Build native ASCII Magic screensaver against QuickJS (compile quickjs.c with -O1 on Geode LX)
ascii: xo1-ascii

xo1-ascii: src/xo1-ascii.c $(QUICKJS_DIR)/libquickjs.a
	$(CC) $(CFLAGS) -I$(QUICKJS_DIR) -I/usr/include/freetype2 src/xo1-ascii.c $(QUICKJS_DIR)/libquickjs.a -o $@ -lX11 -lfreetype -lm -ldl -lpthread

install: all
	install -d $(PREFIX)/cores $(PREFIX)/roms/saves $(PREFIX)/roms/bios $(PREFIX)/screenshots $(PREFIX)/photos $(PREFIX)/disks $(PREFIX)/ascii-art
	install -m 755 xo1d $(PREFIX)/xo1d
	install -m 755 xo1-emu $(PREFIX)/xo1-emu
	install -m 755 mac-voice-fx $(PREFIX)/mac-voice-fx
	install -m 755 bili-player $(PREFIX)/bili-player
	if [ -f xo1-ascii ]; then install -m 755 xo1-ascii $(PREFIX)/xo1-ascii; fi
	if [ -f data/ascii-manifest.tsv ]; then install -m 644 data/ascii-manifest.tsv $(PREFIX)/ascii-art/manifest.tsv; fi
	install -m 755 tools/mac-agent.py $(PREFIX)/mac-agent.py
	install -m 755 tools/ncm-backend.py $(PREFIX)/ncm-backend.py
	install -m 755 tools/bili-backend.py $(PREFIX)/bili-backend.py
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
	rm -f xo1d xo1-emu xo1-ascii mac-voice-fx bili-player
