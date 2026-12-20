/* SPDX-License-Identifier: GPL-3.0-or-later */
/* racer_snd.h: the sounds of FART Racer, all of them calculated, in a thread of their own */
#ifndef LINHT_MENU_RACER_SND_H
#define LINHT_MENU_RACER_SND_H

#include <stdatomic.h>

/* what the game says. The events count up, each step is one more sound */
struct racer_snd {
    atomic_int engine;             /* on or off */
    atomic_int v, slip;            /* units per second, 1/100 rad */
    atomic_int more; /* a coin too many */
    atomic_int coin, full, bump, beep, go, fart, shot, hit, click, drop, pad, jump;
    atomic_int qrm;                /* in a cloud */
    atomic_int pecker, fade, sonde; /* the Woodpecker, QSB, the ionosonde */
    atomic_int music;              /* 0 none, 1 title, 2 race, 3 last lap */
    atomic_int win, lose;
    atomic_int quiet;              /* pause */
    atomic_int no_music;           /* the player does not want it */
};
extern struct racer_snd rs;

void racer_snd_start(void);
void racer_snd_stop(void);
/* n samples, 48 kHz mono */
void racer_synth(short *out, int n);

#endif
