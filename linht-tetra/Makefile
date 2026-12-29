# SPDX-License-Identifier: GPL-3.0-or-later
# linht-tetra, builds on the LinHT (libtetra, alsa in the image).
# The speech codec is OpenACELP-neural (submodule, GPL-3.0-or-later): its
# OpenACELP (the same as the image's) for transmit and the standard
# receive voice, and its FARGAN decoder for the neural one (16 kHz), with
# the FARGAN runtime of Opus (BSD) it carries. All compiled in, so encoder,
# decoder and the features FARGAN takes from the decoder always match.
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra
PREFIX ?= /usr
OAN = OpenACELP-neural
OA = $(OAN)/third_party/openacelp
DNN = $(OAN)/third_party/opus/dnn
SRC = linht-tetra.c slots.c mod.c dem.c ../linht-m17/dsp.c ../nr/nr.c ../nr/gtcrn.c
CODEC = $(OA)/src/oa_bits.c $(OA)/src/oa_dec.c $(OA)/src/oa_dsp.c $(OA)/src/oa_enc.c $(OA)/src/oa_tables_tetra.c \
	$(OAN)/src/oafargan.c $(OAN)/src/tetra_feat.c $(OAN)/model/fargan_data.c \
	$(DNN)/fargan.c $(DNN)/nnet.c $(DNN)/nnet_default.c $(DNN)/parse_lpcnet_weights.c
CODEC_INC = -I$(OA)/include -I$(OAN)/include
CODEC_PRIV = -DSUPPRESS_PERF_WARNINGS -I$(OA)/src -I$(OAN)/src -I$(OAN)/model -I$(OAN)/third_party/opus \
	-I$(DNN) -I$(OAN)/third_party/opus/celt -I$(OAN)/third_party/opus/include

# the codec apart: C17 and the warnings of its own build
codec.a: $(CODEC)
	rm -f $@ && mkdir -p codec.o
	for f in $(CODEC); do $(CC) $(CFLAGS) -w -std=gnu17 $(CODEC_INC) $(CODEC_PRIV) -c $$f -o codec.o/$$(basename $$f .c).o || exit 1; done
	$(AR) rcs $@ codec.o/*.o

linht-tetra: $(SRC) codec.a slots.h mod.h dem.h tetra_keys.h tetra_roam.h ../rxagc/rx_agc.h ../rxagc/rx_level.h ../rxagc/rx_meter.h ../linht-cal/caltab.h ../nr/nr.h ../nr/gtcrn.h ../nr/gtcrn_weights.h
	$(CC) $(CFLAGS) $(CODEC_INC) $(LDFLAGS) -std=gnu11 -o $@ $(SRC) codec.a -ltetra -lasound -lsx1255 -llinht-ctrl -lpthread -lm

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
	rm -rf linht-tetra test_txcal test_roam codec.a codec.o

.PHONY: install clean test
