# SPDX-License-Identifier: GPL-3.0-or-later
# linht-tetra, builds on the LinHT (libtetra, openacelp, alsa in the image)
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr
SRC = linht-tetra.c slots.c mod.c dem.c ../linht-m17/dsp.c ../nr/nr.c ../nr/gtcrn.c

linht-tetra: $(SRC) slots.h mod.h dem.h tetra_keys.h tetra_roam.h ../rxagc/rx_agc.h ../rxagc/rx_level.h ../rxagc/rx_meter.h ../linht-cal/caltab.h ../nr/nr.h ../nr/gtcrn.h ../nr/gtcrn_weights.h
	$(CC) $(CFLAGS) $(LDFLAGS) -std=gnu11 -o $@ $(SRC) -ltetra -lopenacelp -lasound -lsx1255 -llinht-ctrl -lpthread -lm

install: linht-tetra
	install -D -m 0755 linht-tetra $(DESTDIR)$(PREFIX)/bin/linht-tetra

# the loader of tx_cal.yaml, with a default file of the test, and the
# cell roaming against a simulated network
test: test_txcal.c mod.c mod.h test_roam.c tetra_roam.h
	$(CC) -O2 -Wall -Wextra -std=gnu11 -DTX_CAL_DEFAULT='"test_txcal_default.yaml"' -o test_txcal test_txcal.c mod.c -lm
	./test_txcal
	$(CC) -O2 -Wall -Wextra -std=gnu11 -o test_roam test_roam.c -lm
	./test_roam

clean:
	rm -f linht-tetra test_txcal test_roam

.PHONY: install clean test
