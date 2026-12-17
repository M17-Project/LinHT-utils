# SPDX-License-Identifier: GPL-3.0-or-later
# linht-m17, builds on the LinHT (libm17, zeromq, alsa, systemd, libsx1255,
# liblinht-ctrl in the image).
# Codec2 is Codec2-mod (split-no-doubles), a submodule compiled in.
# Stream signatures: m17sig.c/.h (the same files as gr-m17's), micro-ecc and
# sha-2 (submodules, the commits gr-m17 uses), compiled in.
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr
SRC = linht-m17.c rx.c tx.c dsp.c sign.c m17sig.c sha-2/sha-256.c micro-ecc/uECC.c
C2 = $(wildcard codec2-mod/src/*.c)

linht-m17: $(SRC) $(C2) rx.h tx.h dsp.h vagc.h sign.h m17sig.h ../rxagc/rx_agc.h ../rxagc/rx_level.h ../linht-cal/caltab.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -Icodec2-mod/inc -Imicro-ecc -Isha-2 $(LDFLAGS) -std=gnu11 -o $@ $(SRC) $(C2) \
		-lm17 -lzmq -lasound -lsystemd -lsx1255 -llinht-ctrl -lpthread -lm

install: linht-m17
	install -D -m 0755 linht-m17 $(DESTDIR)$(PREFIX)/bin/linht-m17

clean:
	rm -f linht-m17

.PHONY: install clean
