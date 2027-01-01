# SPDX-License-Identifier: GPL-3.0-or-later
# linht-menu: builds on the LinHT (gcc, raylib, libsystemd, libsx1255,
# liblinht-ctrl and openacelp are in the image).
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter
PREFIX ?= /usr

all: linht-menu

linht-menu: menu.c icons.h keypad.c keypad.h ../linht-cal/caltab.h ../linht-tetra/tetra_keys.h ../linht-m17/m17_keys.h lcd_backlight.h font6x12.h spectrum.c spectrum.h sats.c sats.h fart.c fart.h demo.c demo.h extra.c extra.h render3d.c render3d.h tonegen.c tonegen.h ring.c ring.h racer.c racer.h racer_snd.c racer_snd.h racer_assets.h racer_assets.bin ../rxagc/rx_agc.h ../volume_ctrl/knob.h ../rxagc/rx_level.h sms_edit.c sms_edit.h log.c log.h
	$(CC) $(CFLAGS) -o $@ menu.c keypad.c spectrum.c sats.c fart.c demo.c extra.c render3d.c tonegen.c ring.c racer.c racer_snd.c sms_edit.c log.c -lt9 -lraylib -lsystemd -lsqlite3 -lsx1255 -llinht-ctrl -lpredict -lasound -lpthread -lm

install: all
	install -D -m 0755 linht-menu $(DESTDIR)$(PREFIX)/bin/linht-menu
	install -D -m 0755 linht-tle-fetch $(DESTDIR)$(PREFIX)/bin/linht-tle-fetch
	install -D -m 0644 linht-menu.service $(DESTDIR)/lib/systemd/system/linht-menu.service
	install -D -m 0644 linht-keypad-dark.service $(DESTDIR)/lib/systemd/system/linht-keypad-dark.service

# the LOG on the PC (sqlite3), no radio needed
test: test_log.c log.c log.h
	$(CC) -O2 -Wall -Wextra -std=gnu11 -o test_log test_log.c log.c -lsqlite3 -lm
	./test_log

clean:
	rm -f linht-menu test_log test_log.db

.PHONY: all install clean test
