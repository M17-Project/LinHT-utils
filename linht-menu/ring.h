/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ring.h: ringtones, for messages that arrive. Melodies as RTTTL text
 * ("name:d=4,o=5,b=120:8e6,8d6,..."), some in ring.c. The user's own are files
 * in RING_DIR: RTTTL (.rtttl, .txt) or sound (.mp3, .ogg, .wav, up to 5 MB, the
 * first 30 s). The name is the file's without extension.
 */
#ifndef LINHT_MENU_RING_H
#define LINHT_MENU_RING_H

#include <stdbool.h>

#define RING_DIR "/var/lib/linht/ringtones"
#define RING_NAME 14 /* with the 0 at the end: what fits into a row of Setup */
#define RING_MAX 40

/* the names of all melodies, the own ones last, returns how many */
int ring_list(char (*name)[RING_NAME], int max);
/* play one (a running one ends), false: there is none of that name. Waits up
 * to 3 s for the speaker, the last call may still hold it */
bool ring_play(const char *name);
void ring_stop(void);
bool ring_on(void);
/* a sound file could not be read, told once */
bool ring_failed(void);

/* a melody to samples, 48 kHz mono, returns how many, 0: not a melody */
int ring_make(const char *rtttl, short *out, int max);

#endif
