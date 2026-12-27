# SPDX-License-Identifier: GPL-3.0-or-later
# linht-ft8, builds on the LinHT (alsa, libsx1255, liblinht-ctrl, fftw in the
# image), kgoba's ft8_lib (MIT, submodule ft8_lib) and WSJT-X's wsprd in
# rtlsdr-wsprd's library form (GPL-3.0, submodule rtlsdr-wsprd) compiled in
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr
FT8 = ft8_lib/ft8/constants.c ft8_lib/ft8/crc.c ft8_lib/ft8/decode.c ft8_lib/ft8/encode.c \
      ft8_lib/ft8/ldpc.c ft8_lib/ft8/message.c ft8_lib/ft8/text.c ft8_lib/common/monitor.c \
      ft8_lib/fft/kiss_fft.c ft8_lib/fft/kiss_fftr.c
W = rtlsdr-wsprd/wsprd
WSPR = $(W)/wsprd.c $(W)/wsprd_utils.c $(W)/wsprsim_utils.c $(W)/fano.c $(W)/tab.c $(W)/nhash.c
INC = -Ift8_lib -I$(W)
SRC = linht-ft8.c usb.c ftx_rx.c wspr_rx.c $(FT8) $(WSPR)

linht-ft8: $(SRC) usb.h ftx_rx.h wspr_rx.h ../rxagc/rx_agc.h ../rxagc/rx_level.h ../rxagc/rx_meter.h ../linht-cal/caltab.h
	$(CC) $(CFLAGS) $(LDFLAGS) -std=gnu11 $(INC) -o $@ $(SRC) -lasound -lsx1255 -llinht-ctrl -lfftw3f -lpthread -lm

install: linht-ft8
	install -D -m 0755 linht-ft8 $(DESTDIR)$(PREFIX)/bin/linht-ft8

# the receive chain against FT8, FT4 and WSPR signals built here (no hardware)
test: test_ft8.c test_wspr.c usb.c ftx_rx.c wspr_rx.c usb.h ftx_rx.h wspr_rx.h $(FT8) $(WSPR)
	$(CC) -O2 -Wall -Wextra -std=gnu11 $(INC) -o test_ft8 test_ft8.c usb.c ftx_rx.c $(FT8) -lpthread -lm
	./test_ft8
	$(CC) -O2 -Wall -Wextra -std=gnu11 $(INC) -o test_wspr test_wspr.c usb.c wspr_rx.c $(WSPR) -lfftw3f -lm
	./test_wspr

clean:
	rm -f linht-ft8 test_ft8 test_wspr fftw_wisdom.dat
