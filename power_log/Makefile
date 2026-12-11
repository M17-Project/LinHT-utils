# SPDX-License-Identifier: GPL-3.0-or-later
# linht-power-log, builds on the LinHT (libsystemd in the image).
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr

linht-power-log: linht-power-log.c
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -std=gnu11 -o $@ $< -lsystemd

install: linht-power-log
	install -D -m 0755 linht-power-log $(DESTDIR)$(PREFIX)/bin/linht-power-log

clean:
	rm -f linht-power-log

.PHONY: install clean
