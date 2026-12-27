# SPDX-License-Identifier: GPL-3.0-or-later
# linht-analog, builds on the LinHT (alsa, libsx1255, liblinht-ctrl in the image).
# The filters and resamplers are those of linht-m17, the TX correction (DC,
# DPD) for SSB that of linht-tetra.
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr
SRC = linht-analog.c ../linht-m17/dsp.c ../linht-tetra/mod.c ../nr/nr.c ../nr/gtcrn.c

linht-analog: $(SRC) ../linht-m17/dsp.h ../linht-tetra/mod.h ../nr/nr.h ../nr/gtcrn.h ../nr/gtcrn_weights.h ../linht-cal/caltab.h ../rxagc/rx_agc.h ../rxagc/rx_level.h ../rxagc/rx_meter.h pocsag.h aprs.h
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -std=gnu11 -o $@ $(SRC) \
		-lasound -lsx1255 -llinht-ctrl -lpthread -lm

install: linht-analog
	install -D -m 0755 linht-analog $(DESTDIR)$(PREFIX)/bin/linht-analog

# the POCSAG (DAPNET) and APRS decoders on the PC, no radio needed
test: test_pocsag.c pocsag.h test_aprs.c aprs.h
	$(CC) -O2 -Wall -Wextra -std=gnu11 -o test_pocsag test_pocsag.c -lm
	$(CC) -O2 -Wall -Wextra -std=gnu11 -o test_aprs test_aprs.c -lm
	./test_pocsag
	./test_aprs

clean:
	rm -f linht-analog test_pocsag test_aprs

.PHONY: install clean test
