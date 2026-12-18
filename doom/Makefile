# SPDX-License-Identifier: GPL-2.0-or-later
# linht-doom, builds on the LinHT (raylib, alsa in the image)
CC ?= gcc
CFLAGS ?= -O2 -g
PREFIX ?= /usr
DG = doomgeneric/doomgeneric
# all of Doom, without the ports to other systems
SRC = $(filter-out $(DG)/doomgeneric_%.c $(DG)/i_allegro%.c $(DG)/i_sdl%.c,$(wildcard $(DG)/*.c))
OBJ = $(patsubst $(DG)/%.c,build/%.o,$(SRC))
DEF = -std=gnu11 -fsigned-char -fno-strict-aliasing -DNORMALUNIX -DLINUX -D_DEFAULT_SOURCE -DFEATURE_SOUND \
	-DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200 -Istub -I$(DG)

linht-doom: $(OBJ) build/linht-doom.o build/video.o build/lkeypad.o
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ -lraylib -lasound -lpthread -lm

# its warnings are not ours
build/%.o: $(DG)/%.c | build
	$(CC) $(CFLAGS) $(CPPFLAGS) $(DEF) -w -c -o $@ $<
build/linht-doom.o: linht-doom.c port.h | build
	$(CC) $(CFLAGS) $(CPPFLAGS) $(DEF) -Wall -Wextra -c -o $@ $<
build/video.o: video.c port.h ../tests/gui_test/lcd_backlight.h | build
	$(CC) $(CFLAGS) $(CPPFLAGS) -std=gnu11 -Wall -Wextra -c -o $@ $<
build/lkeypad.o: keypad.c port.h | build
	$(CC) $(CFLAGS) $(CPPFLAGS) -std=gnu11 -Wall -Wextra -c -o $@ $<
build:
	mkdir -p build

install: linht-doom
	install -D -m 0755 linht-doom $(DESTDIR)$(PREFIX)/bin/linht-doom

clean:
	rm -rf build linht-doom

.PHONY: install clean
