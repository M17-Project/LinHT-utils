/* SPDX-License-Identifier: GPL-3.0-or-later */
/* tonegen.h: the audio tone generator of EXTRA, to the speaker */
#ifndef LINHT_MENU_TONEGEN_H
#define LINHT_MENU_TONEGEN_H

#include <stdbool.h>

enum tone_wave { TW_SINE, TW_SQUARE, TW_SWEEP, TW_N };
#define TONE_HZ_MIN 20
#define TONE_HZ_MAX 20000

/* also while it plays, the volume knob sets the level. The sweep goes from 100 Hz up to hz in 5 s. */
void tonegen_set(enum tone_wave w, int hz);
bool tonegen_start(void);
void tonegen_stop(void);
bool tonegen_on(void);
/* samples of the signal, 48 kHz mono (the thread, and for tests) */
void tonegen_make(short *out, int n);

#endif
