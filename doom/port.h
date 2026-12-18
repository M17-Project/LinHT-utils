/* SPDX-License-Identifier: GPL-2.0-or-later */
/* port.h: the three parts of linht-doom, apart because raylib, linux/input.h
 * and Doom all have their own KEY_ names */
#ifndef LINHT_DOOM_PORT_H
#define LINHT_DOOM_PORT_H

#include <stdbool.h>
#include <stdint.h>

#define DOOM_W 320
#define DOOM_H 200

/* video.c: the display, raylib as in linht-menu */
bool video_open(void);
void video_frame(const uint32_t *xrgb); /* DOOM_W x DOOM_H */
void video_shot(const char *png);
void video_close(void);

/* keypad.c */
enum pad { P_NONE, P_UP, P_DOWN, P_LEFT, P_RIGHT, P_PTT, P_SIDE, P_ENT, P_ESC, P_STAR, P_HASH, P_0 /* to 9 */ };
bool keypad_open(void);
/* the next press or release, P_NONE: no more */
enum pad keypad_read(bool *down);

#endif
