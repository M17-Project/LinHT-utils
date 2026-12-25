# SPDX-License-Identifier: GPL-3.0-or-later
# linht-m17, builds on the LinHT (libm17, zeromq, alsa, systemd, libsx1255,
# liblinht-ctrl in the image).
# Codec2 is Codec2-mod (split-no-doubles), a submodule compiled in.
# FARGAN (the neural voice) is Codec2-mod-neural, a submodule as well, with
# the parts of Opus it needs. Its model makes the program 3.3 MB larger.
# Stream signatures: m17sig.c/.h (the same files as gr-m17's), micro-ecc and
# sha-2 (submodules, the commits gr-m17 uses), compiled in.
# Encryption: m17crypt.c, AES from tinier-aes (submodule, public domain,
# the commit gr-m17 uses), the keys in m17_keys.h.
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr
SRC = linht-m17.c rx.c tx.c dsp.c sign.c m17sig.c m17crypt.c sha-2/sha-256.c micro-ecc/uECC.c \
	tinier-aes/aes.c ../nr/nr.c ../nr/gtcrn.c
C2 = $(wildcard codec2-mod/src/*.c)
NN = codec2-mod-neural
DNN = $(NN)/third_party/opus/dnn
C2F = $(NN)/src/c2fargan.c $(NN)/src/c2f_features.c $(NN)/model/fargan_data.c \
	$(DNN)/fargan.c $(DNN)/nnet.c $(DNN)/nnet_default.c $(DNN)/parse_lpcnet_weights.c
C2F_INC = -DSUPPRESS_PERF_WARNINGS -I$(NN)/include -I$(NN)/src -I$(NN)/model -I$(NN)/third_party/opus \
	-I$(DNN) -I$(NN)/third_party/opus/celt -I$(NN)/third_party/opus/include -Icodec2-mod/src

linht-m17: $(SRC) $(C2) $(C2F) rx.h tx.h dsp.h vagc.h sign.h m17sig.h m17crypt.h m17_keys.h ../rxagc/rx_agc.h ../rxagc/rx_level.h ../rxagc/rx_meter.h ../linht-cal/caltab.h ../nr/nr.h ../nr/gtcrn.h ../nr/gtcrn_weights.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -Icodec2-mod/inc -Imicro-ecc -Isha-2 -Itinier-aes $(C2F_INC) $(LDFLAGS) -std=gnu11 -o $@ $(SRC) $(C2) $(C2F) \
		-lm17 -lzmq -lasound -lsystemd -lsx1255 -llinht-ctrl -lpthread -lm

install: linht-m17
	install -D -m 0755 linht-m17 $(DESTDIR)$(PREFIX)/bin/linht-m17

clean:
	rm -f linht-m17

.PHONY: install clean
