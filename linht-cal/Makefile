# SPDX-License-Identifier: GPL-3.0-or-later
# linht-cal, builds on the LinHT (alsa, libsx1255, liblinht-ctrl, libsystemd
# in the image). caltab.h, the tables it measures, is used by the others.
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr

linht-cal: linht-cal.c caltab.h txcomp.h ../linht-tetra/mod.c ../linht-tetra/mod.h
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -std=gnu11 -o $@ linht-cal.c ../linht-tetra/mod.c \
		-lasound -lsx1255 -llinht-ctrl -lsystemd -lpthread -lm

install: linht-cal
	install -D -m 0755 linht-cal $(DESTDIR)$(PREFIX)/bin/linht-cal

clean:
	rm -f linht-cal

.PHONY: install clean
