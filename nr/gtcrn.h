/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * gtcrn.h: speech enhancement (noise reduction) with GTCRN, frame by frame.
 * The network and its trained weights: Xiaobin Rong, MIT license,
 * https://github.com/Xiaobin-Rong/gtcrn. This is an implementation of it in
 * plain C, float, without libraries.
 *
 * 16 kHz, blocks of 256 samples (16 ms), 16 ms of delay (windows of 512).
 */
#ifndef GTCRN_H
#define GTCRN_H

#define GTCRN_N 256

struct gtcrn;
struct gtcrn *gtcrn_open(void);
void gtcrn_close(struct gtcrn *g);
void gtcrn_reset(struct gtcrn *g);
/* GTCRN_N samples at full scale 1, in and out can be the same. floor: the
 * least gain of the network per bin, 0 takes the noise out completely */
void gtcrn_run(struct gtcrn *g, const float *in, float *out, float floor);

#endif
