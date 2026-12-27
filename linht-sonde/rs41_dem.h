/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * RS41 demodulator: complex baseband at any rate (the sonde near 0 Hz,
 * within +-6 kHz) to checked frames. A channel low pass, an FM
 * discriminator, a one bit long moving average (the matched filter of
 * 4800 bit/s), the 64-bit sync word looked for at every sample (timing,
 * polarity and frequency offset from it), then the bits of the frame read
 * one bit apart, descrambled, Reed-Solomon corrected and parsed (rs41.h).
 */
#ifndef RS41_DEM_H
#define RS41_DEM_H

#include <complex.h>

#include "rs41.h"

struct rs41_dem;

/* a frame that passed Reed-Solomon: descrambled bytes and what they say;
 * offset_hz: the sonde against 0 Hz */
typedef void (*rs41_frame_cb)(void *user, const uint8_t *frame, int len, const struct rs41_info *info,
                              float offset_hz);

struct rs41_dem *rs41_dem_new(double fs, rs41_frame_cb cb, void *user);
void rs41_dem_push(struct rs41_dem *d, const float complex *x, int n);
void rs41_dem_free(struct rs41_dem *d);

/* frames found by their sync word, and of them the ones Reed-Solomon refused */
void rs41_dem_counts(const struct rs41_dem *d, unsigned *found, unsigned *bad);

#endif
