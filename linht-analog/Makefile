# SPDX-License-Identifier: GPL-3.0-or-later
# linht-analog: FM, AM, USB, LSB, builds on the LinHT (alsa, libsx1255,
# liblinht-ctrl in the image). rx.c is the receiver it shares with
# ../linht-digital. The filters and resamplers are those of linht-m17, the
# TX correction (DC, DPD) for SSB that of linht-tetra.
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr
SRC = linht-analog.c rx.c ../linht-m17/dsp.c ../linht-tetra/mod.c ../nr/nr.c ../nr/gtcrn.c
DEPS = $(SRC) rx.h ../linht-m17/dsp.h ../linht-tetra/mod.h ../nr/nr.h ../nr/gtcrn.h ../nr/gtcrn_weights.h \
	../linht-cal/caltab.h ../rxagc/rx_agc.h ../rxagc/rx_level.h ../rxagc/rx_meter.h

linht-analog: $(DEPS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -std=gnu11 -o $@ $(SRC) \
		-lasound -lsx1255 -llinht-ctrl -lpthread -lm

install: linht-analog
	install -D -m 0755 linht-analog $(DESTDIR)$(PREFIX)/bin/linht-analog

clean:
	rm -f linht-analog

.PHONY: install clean
