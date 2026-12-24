# SPDX-License-Identifier: GPL-3.0-or-later
# linht-cari, builds on the LinHT (zeromq, alsa, libsx1255, liblinht-ctrl,
# libsystemd in the image). The TX correction (DC, DPD) is that of linht-tetra.
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr
SRC = linht-cari.c ../linht-tetra/mod.c

linht-cari: $(SRC) ../linht-tetra/mod.h ../linht-cal/caltab.h ../linht-cal/txcomp.h
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -std=gnu11 -o $@ $(SRC) \
		-lzmq -lFLAC -lasound -lsx1255 -llinht-ctrl -lsystemd -lpthread -lm

install: linht-cari
	install -D -m 0755 linht-cari $(DESTDIR)$(PREFIX)/bin/linht-cari

clean:
	rm -f linht-cari

.PHONY: install clean
