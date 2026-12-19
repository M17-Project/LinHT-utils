/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * nr.h: noise reduction for the audio of the radio modes, around gtcrn.h, at
 * 48, 16 or 8 kHz. Delay: 16 ms for the block, 16 ms in the network, 2 ms for
 * the resampling. The received audio and the microphone each need their own.
 */
#ifndef LINHT_NR_H
#define LINHT_NR_H

#include <stdint.h>

/* settings: MODE: noise_reduction, the bits are the option -n and the command
 * "nr N" of the programs */
#define NR_RX 1
#define NR_TX 2

struct nr;
struct nr *nr_open(int rate);
void nr_close(struct nr *r); /* NULL is ok */
/* forget what it knows about the sound so far: another station, another over */
void nr_reset(struct nr *r);
/* n samples in place, any n */
void nr_run(struct nr *r, float *s, int n); /* full scale 1 */
void nr_run16(struct nr *r, int16_t *s, int n);

#endif
