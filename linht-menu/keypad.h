/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef LINHT_MENU_KEYPAD_H
#define LINHT_MENU_KEYPAD_H

enum key { K_NONE, K_UP, K_DOWN, K_LEFT, K_RIGHT, K_ENT, K_ESC, K_STAR, K_HASH,
           K_0, K_1, K_2, K_3, K_4, K_5, K_6, K_7, K_8, K_9, K_PTT, K_PTT_UP,
           K_SIDE, K_SIDE_UP /* the button below PTT, pressed and released */ };

/* the next key press of /dev/input/keypad, K_NONE when there is none.
 * Never blocks. The arrows repeat while held. */
enum key key_read(void);

#endif
