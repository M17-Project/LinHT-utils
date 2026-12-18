# SPDX-License-Identifier: GPL-3.0-or-later
# linht-siggen, builds on the LinHT (alsa, libsx1255, liblinht-ctrl in the image).
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr

linht-siggen: linht-siggen.c ../linht-cal/caltab.h
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -std=gnu11 -o $@ linht-siggen.c \
		-lasound -lsx1255 -llinht-ctrl -lpthread -lm

install: linht-siggen
	install -D -m 0755 linht-siggen $(DESTDIR)$(PREFIX)/bin/linht-siggen

clean:
	rm -f linht-siggen

.PHONY: install clean
