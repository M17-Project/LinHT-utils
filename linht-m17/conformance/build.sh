#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# build.sh LIBM17: the code under test as a library for adapter.py. LIBM17 is
# a folder with include/m17.h and lib/libm17.a, as "make libm17" of the
# conformance repository leaves it in bin/libm17/COMMIT
set -e
[ -f "$1/lib/libm17.a" ] || { echo "usage: $0 LIBM17_FOLDER" >&2; exit 1; }
L=$(realpath "$1")
cd "$(dirname "$0")"
mkdir -p build
${CC:-gcc} -O2 -g -fPIC -shared -std=gnu11 -Wall -Wextra $CFLAGS \
    -I"$L/include" -I../micro-ecc -I../sha-2 -I../tinier-aes \
    shim.c ../rx.c ../tx.c ../dsp.c ../m17sig.c ../m17crypt.c ../sha-2/sha-256.c ../micro-ecc/uECC.c \
    ../tinier-aes/aes.c -lpthread \
    -Wl,-Bsymbolic -Wl,--whole-archive "$L/lib/libm17.a" -Wl,--no-whole-archive -lm \
    -o build/linht-m17-test.so
