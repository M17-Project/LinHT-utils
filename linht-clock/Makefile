# SPDX-License-Identifier: GPL-3.0-or-later
# linht-clock, builds on the LinHT or with the SDK
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr

linht-clock: linht-clock.c ../gnssd/tty.c ../gnssd/tty.h
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -std=gnu11 -o $@ linht-clock.c ../gnssd/tty.c -lm

install: linht-clock
	install -D -m 0755 linht-clock $(DESTDIR)$(PREFIX)/bin/linht-clock

clean:
	rm -f linht-clock

.PHONY: install clean
