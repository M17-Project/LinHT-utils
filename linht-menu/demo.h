/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * demo.h: the hidden demo of linht-menu. On the main screen:
 * up up down down left right left right 2 2 (B and A are on the 2 key).
 * Any key ends it.
 */
#ifndef LINHT_MENU_DEMO_H
#define LINHT_MENU_DEMO_H

#include "keypad.h"

/* a key of the main screen: 0 it is not part of the code, 1 it is (and is
 * not for the menu), 2 the code is complete */
int demo_konami(enum key k);
/* the music starts; without a sound card the demo is silent */
void demo_start(void);
void demo_stop(void);
/* one frame, the whole display. Between BeginDrawing and EndDrawing. */
void demo_draw(void);

#endif
