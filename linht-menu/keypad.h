/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef LINHT_MENU_KEYPAD_H
#define LINHT_MENU_KEYPAD_H

#include <stdbool.h>

enum key { K_NONE, K_UP, K_DOWN, K_LEFT, K_RIGHT, K_ENT, K_ESC, K_STAR, K_HASH,
           K_0, K_1, K_2, K_3, K_4, K_5, K_6, K_7, K_8, K_9, K_PTT, K_PTT_UP,
           K_SIDE, K_SIDE_UP, /* the button below PTT, pressed and released */
           K_SHOT, /* up while that button is held: a screenshot */
           K_HASH_UP, /* # released */
           K_STAR_LONG /* * held STAR_LONG_S: the keypad lock. A short * comes
                        * as K_STAR when it is let go */ };

/* open the keypad, key_read() does it too: the keys pressed from then on
 * wait for key_read() */
bool key_open(void);
/* the next key press of the keypad, K_NONE when there is none.
 * Never blocks. The arrows repeat while held. */
enum key key_read(void);
/* is it held down now, as far as key_read() has read (arrows, digits, PTT, ENT) */
bool key_held(enum key k);
/* the keypad lock: key_held() says "not held" while it is on, for the
 * games that read held keys (the menu drops the keys themselves) */
void key_lock(bool on);

#endif
