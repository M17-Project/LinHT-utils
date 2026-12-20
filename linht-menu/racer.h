/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * racer.h: FART Racer, three laps against two others. It knows nothing of the
 * display and the keys: it gets what is held, and draws into 160 x 128 pixels.
 */
#ifndef LINHT_MENU_RACER_H
#define LINHT_MENU_RACER_H

#include <stdbool.h>

#include "render3d.h"

struct racer_held { /* held down right now */
    bool left, right, brake, fire;
};
enum racer_press { RP_ENT, RP_ESC, RP_LEFT, RP_RIGHT, RP_MUSIC, RP_SHELL, RP_LIGHT, RP_OIL, RP_DOWN };

void racer_start(void);
/* one press of a key, false: leave */
bool racer_press(enum racer_press k);
/* dt seconds on, then the next frame, 160 x 128 */
void racer_frame(double dt, const struct racer_held *h, struct r3_rgb *fb);
/* the display stays lit: always while the game is open */
bool racer_awake(void);
void racer_stop(void);

#endif
