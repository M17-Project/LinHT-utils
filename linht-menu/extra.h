/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * extra.h: the games and tests of EXTRA (the # tile of linht-menu). Each one
 * has the whole display, and draws into its own picture of 160 x 128 pixels.
 */
#ifndef LINHT_MENU_EXTRA_H
#define LINHT_MENU_EXTRA_H

#include <stdbool.h>

#include "keypad.h"

enum extra_app { X_BLOCKS, X_SNAKE, X_CPU, X_MEM, X_STRESS, X_M33, X_RACER };

void extra_start(enum extra_app a);
void extra_stop(void);
/* a key, false: leave */
bool extra_key(enum key k);
/* the next frame, 160 x 128 pixels R, G, B, 255 */
const void *extra_frame(void);
/* frames per second it wants */
int extra_fps(void);
/* something runs: the display stays on */
bool extra_awake(void);
/* for the stress test, once a second: degrees C, W (NAN unknown) and % of
 * the battery */
void extra_power(double temp, double watt, double soc);

#endif
