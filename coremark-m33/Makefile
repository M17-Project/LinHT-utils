# SPDX-License-Identifier: GPL-3.0-or-later
# linht-coremark-m33.fw: CoreMark for the Cortex-M33 of the i.MX93. The image
# takes the built file of this folder, it has no compiler for the M33. Build
# it again on a PC with arm-none-eabi-gcc after a change:  make
CROSS ?= arm-none-eabi-
CM = ../coremark
OUT = linht-coremark-m33.fw
# -O2 as linht-coremark on the A55 cores
CFLAGS = -mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard -O2 -std=gnu11 -ffreestanding \
	 -Wall -Wextra -Wno-unused-parameter
DEFS = -DPERFORMANCE_RUN=1 -DITERATIONS=0 -DFLAGS_STR='"-O2"' -I. -I$(CM)
SRCS = start.c core_portme.c $(CM)/core_main.c $(CM)/core_list_join.c $(CM)/core_matrix.c \
       $(CM)/core_state.c $(CM)/core_util.c

$(OUT): $(SRCS) core_portme.h m33.ld Makefile
	$(CROSS)gcc $(CFLAGS) $(DEFS) -nostartfiles -T m33.ld $(SRCS) -s -Wl,-z,max-page-size=16 -o $@ --specs=nosys.specs -lgcc -lc
	chmod 644 $@
	$(CROSS)size $@

clean:
	rm -f $(OUT)

.PHONY: clean
