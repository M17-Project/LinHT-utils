# SPDX-License-Identifier: GPL-3.0-or-later
# linht-tetra, builds on the LinHT (libtetra, openacelp, alsa in the image)
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr
SRC = linht-tetra.c slots.c mod.c dem.c ../linht-m17/dsp.c ../nr/nr.c ../nr/gtcrn.c

linht-tetra: $(SRC) slots.h mod.h dem.h ../rxagc/rx_agc.h ../rxagc/rx_level.h ../rxagc/rx_meter.h ../linht-cal/caltab.h ../nr/nr.h ../nr/gtcrn.h ../nr/gtcrn_weights.h
	$(CC) $(CFLAGS) $(LDFLAGS) -std=gnu11 -o $@ $(SRC) -ltetra -lopenacelp -lasound -lsx1255 -llinht-ctrl -lpthread -lm

install: linht-tetra
	install -D -m 0755 linht-tetra $(DESTDIR)$(PREFIX)/bin/linht-tetra

clean:
	rm -f linht-tetra

.PHONY: install clean
