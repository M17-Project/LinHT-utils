/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * drift.h: how far the frequency of the LinHT moves while it transmits.
 *
 * While it transmits the crystal of the SX1255 gets warm and the frequency
 * moves by up to 100 Hz at 435 MHz, differently after each pause. The SX1255
 * also makes the clock of the I2S, so the SAI of the i.MX93 can count it (one
 * count is 125 ns) against its own clock (7.5 ns) from the crystal of the
 * processor. That one gets warm as well, but slowly and evenly.
 *
 * A Kalman filter tells the two apart by their shapes. Its state, in Hz at
 * DRIFT_REF:
 *   x[0]  SX1255, fast part: goes to 0 with 1.2 s
 *   x[1]  SX1255, slow part: goes to 0 with 7 s
 *   x[2]  the processor's crystal against the SX1255 when warm
 *   x[3]  the slope of x[2], Hz/s
 *   x[4]  what is counted: the sum of x[0] to x[2] over the time
 * The drift is x[0] + x[1]. The start values come from the power, and for the
 * slow part from the heat that is left of the transmission before.
 *
 * The numbers are from one radio at room temperature, see README.md.
 */
#ifndef LINHT_RADE_DRIFT_H
#define LINHT_RADE_DRIFT_H

#include <fcntl.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DRIFT_REF 435e6 /* the middle of the 70 cm band: the state in Hz there */
#define DRIFT_T1 1.2
#define DRIFT_T2 7.0
#define DRIFT_TOFF 9.5  /* cooling in the pauses */
#define DRIFT_BITS 8e6  /* I2S clock: 2 x 32 bits at 125 kHz */
#define DRIFT_TICKS (400e6 / 3) /* the clock of the SAI */
#define DRIFT_SKIP 0.3  /* s, the counters start with the stream */

struct drift {
    double x[5], C[5][5];
    double t, t0;      /* the state is of t, the transmission began at t0 */
    double heat, goal; /* of the slow part: now, when warm */
    double off;        /* the end of the last transmission */
    bool on, cold;
    /* the counters */
    int fb, ft;
    bool run;          /* they count */
    uint32_t bits, ticks;
    double sum;
};

static inline double drift_mix(double watt, double lo, double hi) /* 0.1 W, 1 W */
{
    double k = (sqrt(watt) - sqrt(0.1)) / (1 - sqrt(0.1));

    return lo + (k < 0 ? 0 : k > 1.2 ? 1.2 : k) * (hi - lo);
}

static inline void drift_init(struct drift *d)
{
    memset(d, 0, sizeof(*d));
    d->cold = true;
    d->fb = d->ft = -1;
}

/* the transmission begins */
static inline void drift_on(struct drift *d, double now, double watt)
{
    const double sd[5] = { 5, d->cold ? 12 : 7, 1e5, 0.6, 1e3 };

    d->goal = drift_mix(watt, 74, 108);
    d->heat *= exp(-(now - d->off) / DRIFT_TOFF);
    d->x[0] = drift_mix(watt, 35, 60);
    d->x[1] = d->heat - d->goal;
    d->x[2] = 0;
    d->x[3] = drift_mix(watt, 1.2, 2.4);
    d->x[4] = 0;
    memset(d->C, 0, sizeof(d->C));
    for (int i = 0; i < 5; i++)
        d->C[i][i] = sd[i] * sd[i];
    d->t = d->t0 = now;
    d->on = true;
    d->cold = d->run = false;
    d->sum = 0;
}

static inline void drift_step(struct drift *d, double now)
{
    const double q[5] = { 4 * 4, 1.5 * 1.5, 1e-4, 0.05 * 0.05, 0 };
    const double h = now - d->t;
    double A[5][5] = { { 0 } }, B[5][5], x[5];

    if (h <= 0)
        return;
    d->t = now;
    A[0][0] = exp(-h / DRIFT_T1);
    A[1][1] = exp(-h / DRIFT_T2);
    A[2][2] = A[3][3] = A[4][4] = 1;
    A[2][3] = A[4][2] = h;
    A[4][0] = DRIFT_T1 * (1 - A[0][0]);
    A[4][1] = DRIFT_T2 * (1 - A[1][1]);
    A[4][3] = h * h / 2;
    for (int i = 0; i < 5; i++) {
        x[i] = 0;
        for (int j = 0; j < 5; j++) {
            x[i] += A[i][j] * d->x[j];
            B[i][j] = 0;
            for (int k = 0; k < 5; k++)
                B[i][j] += A[i][k] * d->C[k][j];
        }
    }
    memcpy(d->x, x, sizeof(x));
    for (int i = 0; i < 5; i++)
        for (int j = 0; j < 5; j++) {
            d->C[i][j] = i == j ? q[i] * h : 0;
            for (int k = 0; k < 5; k++)
                d->C[i][j] += B[i][k] * A[j][k];
        }
}

/* what the counters say, z: Hz x s since they began */
static inline void drift_count(struct drift *d, double now, double z)
{
    double K[5], c[5], S, e;

    drift_step(d, now);
    memcpy(c, d->C[4], sizeof(c));
    S = c[4] + 1.2 * 1.2;
    e = z - d->x[4];
    for (int i = 0; i < 5; i++) {
        K[i] = d->C[i][4] / S;
        d->x[i] += K[i] * e;
    }
    for (int i = 0; i < 5; i++)
        for (int j = 0; j < 5; j++)
            d->C[i][j] -= K[i] * c[j];
}

/* Hz above the frequency when warm, at the time at, at the carrier hz */
static inline double drift_hz(const struct drift *d, double at, uint32_t hz)
{
    const double h = at > d->t ? at - d->t : 0;

    return (d->x[0] * exp(-h / DRIFT_T1) + d->x[1] * exp(-h / DRIFT_T2)) * hz / DRIFT_REF;
}

/* the transmission has ended */
static inline void drift_off(struct drift *d, double now)
{
    if (!d->on)
        return;
    drift_step(d, now);
    d->heat = d->goal + d->x[1];
    d->off = now;
    d->on = false;
}

/* ---- the counters of SAI1, files of the driver fsl-sai ------------------------ */

#define DRIFT_SAI "/sys/bus/platform/drivers/fsl-sai/443b0000.sai/tx_"

static inline bool drift_read(int fd, uint32_t *v)
{
    char b[32];
    ssize_t n = fd < 0 ? -1 : pread(fd, b, sizeof(b) - 1, 0);

    if (n <= 0)
        return false;
    b[n] = 0;
    *v = (uint32_t)strtoul(b, NULL, 0);
    return true;
}

/* each 50 ms while transmitting. Without the counters the start values and
 * the time constants are all there is. */
static inline void drift_poll(struct drift *d, double now)
{
    uint32_t b, t;

    if (!d->on || now - d->t0 < DRIFT_SKIP)
        return;
    if (d->fb < 0) {
        d->fb = open(DRIFT_SAI "bitcnt", O_RDONLY | O_CLOEXEC);
        d->ft = open(DRIFT_SAI "bitcnt_latched_timestamp", O_RDONLY | O_CLOEXEC);
    }
    /* reading the bits keeps the time that belongs to them */
    if (!drift_read(d->fb, &b) || !drift_read(d->ft, &t))
        return;
    if (!t) { /* the driver leaves the clock off */
        int f = open(DRIFT_SAI "timestamp_enable", O_WRONLY | O_CLOEXEC);
        if (f >= 0) {
            if (write(f, "1", 1) != 1)
                d->run = false;
            close(f);
        }
        return;
    }
    if (d->run) {
        const double db = (uint32_t)(b - d->bits), dt = (uint32_t)(t - d->ticks);
        const double e = db - dt * (DRIFT_BITS / DRIFT_TICKS);
        if (dt < 0.02 * DRIFT_TICKS) /* too early */
            return;
        if (fabs(e) > 200e-6 * db + 2) { /* a gap: the crystals never differ by that much */
            d->C[4][4] += 1e6;
        } else {
            d->sum += e * (DRIFT_REF / DRIFT_BITS);
            drift_count(d, now, d->sum);
        }
    }
    d->run = true;
    d->bits = b;
    d->ticks = t;
}

#endif
