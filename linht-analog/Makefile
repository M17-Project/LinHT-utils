# SPDX-License-Identifier: GPL-3.0-or-later
# linht-analog and the programs of the other modes on the same receiver,
# build on the LinHT (alsa, libsx1255, liblinht-ctrl in the image).
# The filters and resamplers are those of linht-m17, the TX correction (DC,
# DPD) for SSB that of linht-tetra.
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr
SRC = linht-analog.c ../linht-m17/dsp.c ../linht-tetra/mod.c ../nr/nr.c ../nr/gtcrn.c
DEPS = $(SRC) ../linht-m17/dsp.h ../linht-tetra/mod.h ../nr/nr.h ../nr/gtcrn.h ../nr/gtcrn_weights.h \
	../linht-cal/caltab.h ../rxagc/rx_agc.h ../rxagc/rx_level.h ../rxagc/rx_meter.h \
	pocsag.h aprs.h dmr.h fsk4.h mfilt.h dvfec.h ysf.h nxdn.h dstar.h dpmr.h

# linht-analog: FM, AM, USB, LSB. The others, a program each from the same
# source: the same receiver with that mode's decoder, receive only
MODES = linht-dapnet linht-aprs linht-dmr linht-ysf linht-nxdn linht-dstar linht-dpmr
PROGS = linht-analog $(MODES)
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

# the decoders on the PC (DAPNET, APRS, DMR, YSF, NXDN, D-STAR, dPMR), no radio needed
TESTS = test_pocsag test_aprs test_dmr test_ysf test_nxdn test_dstar test_dpmr
test: $(TESTS)
	for t in $(TESTS); do ./$$t || exit 1; done

test_%: test_%.c pocsag.h aprs.h dmr.h fsk4.h mfilt.h dvfec.h ysf.h nxdn.h dstar.h dpmr.h
	$(CC) -O2 -Wall -Wextra -std=gnu11 -o $@ $< -lm

clean:
	rm -f $(PROGS) $(TESTS)

.PHONY: all install clean test
