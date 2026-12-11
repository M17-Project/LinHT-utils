# SPDX-License-Identifier: GPL-3.0-or-later
# linht-fbmsg, builds on the LinHT or with the SDK
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr

linht-fbmsg: linht-fbmsg.c ../linht-menu/font6x12.h
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -std=gnu11 -o $@ linht-fbmsg.c

install: linht-fbmsg
	install -D -m 0755 linht-fbmsg $(DESTDIR)$(PREFIX)/bin/linht-fbmsg

clean:
	rm -f linht-fbmsg

.PHONY: install clean
