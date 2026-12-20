# SPDX-License-Identifier: GPL-3.0-or-later
# linht-rade, builds on the LinHT (alsa, libsx1255, liblinht-ctrl in the image)
# with librade (https://github.com/freedv/rade_c). The resamplers are those of
# linht-m17, the TX correction (DC, IQ, DPD) that of linht-tetra.
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr
SRC = linht-rade.c ../linht-m17/dsp.c ../linht-tetra/mod.c ../nr/nr.c ../nr/gtcrn.c

linht-rade: $(SRC) drift.h rxafc.h ../rxagc/rx_agc.h ../rxagc/rx_level.h ../rxagc/rx_meter.h ../linht-m17/dsp.h ../linht-m17/vagc.h ../linht-tetra/mod.h ../nr/nr.h ../nr/gtcrn.h ../nr/gtcrn_weights.h ../linht-cal/caltab.h
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -std=gnu11 -o $@ $(SRC) \
		-lrade -lasound -lsx1255 -llinht-ctrl -lpthread -lm

install: linht-rade
	install -D -m 0755 linht-rade $(DESTDIR)$(PREFIX)/bin/linht-rade

clean:
	rm -f linht-rade

.PHONY: install clean
