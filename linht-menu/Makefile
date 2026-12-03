# linht-menu: builds on the LinHT (gcc, raylib, libsystemd, libsx1255,
# liblinht-ctrl and openacelp are in the image).
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter
PREFIX ?= /usr

all: linht-menu linht-acelp-play

linht-menu: menu.c keypad.c keypad.h lcd_backlight.h font6x12.h
	$(CC) $(CFLAGS) -o $@ menu.c keypad.c -lraylib -lsystemd -lsqlite3 -lsx1255 -llinht-ctrl -lm

linht-acelp-play: acelp-play.c
	$(CC) $(CFLAGS) -o $@ acelp-play.c -lopenacelp

install: all
	install -D -m 0755 linht-menu $(DESTDIR)$(PREFIX)/bin/linht-menu
	install -D -m 0755 linht-acelp-play $(DESTDIR)$(PREFIX)/bin/linht-acelp-play
	install -D -m 0755 tetra-rx.sh $(DESTDIR)$(PREFIX)/libexec/linht-menu/tetra-rx.sh
	install -D -m 0644 linht-menu.service $(DESTDIR)/lib/systemd/system/linht-menu.service
	install -D -m 0644 linht-gui-test-menu.conf $(DESTDIR)/lib/systemd/system/linht-gui-test.service.d/50-linht-menu.conf

clean:
	rm -f linht-menu linht-acelp-play

.PHONY: all install clean
