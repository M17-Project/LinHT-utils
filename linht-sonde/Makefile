# SPDX-License-Identifier: GPL-3.0-or-later
# linht-sonde, builds on the LinHT (alsa, libsx1255, liblinht-ctrl in the image)
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr
SRC = linht-sonde.c rs41.c rs41_dem.c

linht-sonde: $(SRC) rs41.h rs41_dem.h ../rxagc/rx_agc.h ../rxagc/rx_level.h ../rxagc/rx_meter.h ../linht-cal/caltab.h
	$(CC) $(CFLAGS) $(LDFLAGS) -std=gnu11 -o $@ $(SRC) -lasound -lsx1255 -llinht-ctrl -lm

install: linht-sonde
	install -D -m 0755 linht-sonde $(DESTDIR)$(PREFIX)/bin/linht-sonde

# frames, Reed-Solomon and the demodulator against built frames (no hardware)
test: test_rs41.c rs41.c rs41_dem.c rs41.h rs41_dem.h
	$(CC) -O2 -Wall -Wextra -std=gnu11 -o test_rs41 test_rs41.c rs41.c rs41_dem.c -lm
	./test_rs41

clean:
	rm -f linht-sonde test_rs41
