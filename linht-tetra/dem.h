/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Streaming pi/4-DQPSK demodulator, after tetra_demod of libtetra. */
#ifndef DEM_H
#define DEM_H

#include <complex.h>
#include <stdint.h>

/* soft bits, > 0 means 1, n of them */
typedef void (*dem_cb)(void *user, const int8_t *soft, unsigned n);

struct dem;
struct dem *dem_new(double fs, dem_cb cb, void *user);
void dem_free(struct dem *d);
void dem_push(struct dem *d, const float complex *x, unsigned n);
/* no lock: estimate timing and carrier offset again */
void dem_reacquire(struct dem *d);
double dem_offset_hz(const struct dem *d);

#endif
