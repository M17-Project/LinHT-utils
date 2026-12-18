# SPDX-License-Identifier: GPL-3.0-or-later
# linht-volume-ctrl, builds on the LinHT (alsa in the image).
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr

linht-volume-ctrl: linht-volume-ctrl.c knob.h
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -std=gnu11 -o $@ $< -lasound -lm

install: linht-volume-ctrl
	install -D -m 0755 linht-volume-ctrl $(DESTDIR)$(PREFIX)/bin/linht-volume-ctrl

clean:
	rm -f linht-volume-ctrl

.PHONY: install clean
