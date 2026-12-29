# SPDX-License-Identifier: GPL-3.0-or-later
# linht-digital: a program per receive-only data and digital voice mode,
# from linht-digital.c, on the receiver of linht-analog (../linht-analog/rx.c).
# Builds on the LinHT (alsa, libsx1255, liblinht-ctrl in the image).
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr
SRC = linht-digital.c ../linht-analog/rx.c ../linht-m17/dsp.c
HDRS = pocsag.h aprs.h dmr.h fsk4.h mfilt.h dvfec.h ysf.h nxdn.h dstar.h dpmr.h
DEPS = $(SRC) $(HDRS) ../linht-analog/rx.h ../linht-m17/dsp.h ../linht-cal/caltab.h \
	../rxagc/rx_agc.h ../rxagc/rx_level.h ../rxagc/rx_meter.h

PROGS = linht-dapnet linht-aprs linht-dmr linht-ysf linht-nxdn linht-dstar linht-dpmr
linht-dapnet: MODE = -DLINHT_DAPNET
linht-aprs: MODE = -DLINHT_APRS
linht-dmr: MODE = -DLINHT_DMR
linht-ysf: MODE = -DLINHT_YSF
linht-nxdn: MODE = -DLINHT_NXDN
linht-dstar: MODE = -DLINHT_DSTAR
linht-dpmr: MODE = -DLINHT_DPMR

all: $(PROGS)

$(PROGS): $(DEPS)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) -std=gnu11 $(MODE) -o $@ $(SRC) \
		-lasound -lsx1255 -llinht-ctrl -lpthread -lm

install: $(PROGS)
	for p in $(PROGS); do install -D -m 0755 $$p $(DESTDIR)$(PREFIX)/bin/$$p; done

# the decoders on the PC, no radio needed
TESTS = test_pocsag test_aprs test_dmr test_ysf test_nxdn test_dstar test_dpmr
test: $(TESTS)
	for t in $(TESTS); do ./$$t || exit 1; done

test_%: test_%.c $(HDRS)
	$(CC) -O2 -Wall -Wextra -std=gnu11 -o $@ $< -lm

clean:
	rm -f $(PROGS) $(TESTS)

.PHONY: all install clean test
