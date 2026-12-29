/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * txcomp.h: the SX1255's transmit response at 125 kS/s and its inverse.
 *
 * The chip's interpolation from the 125 kS/s stream to its DAC droops: -0.6
 * dB at 12.5 kHz, -2.3 dB at 25 kHz, -7.8 dB at 45 kHz, -9.7 dB at 50 kHz
 * from the carrier, symmetric. Measured 2026-12-07 through the chip's own
 * loopback (linht-cal txresp: a tone at each offset, the receiver retuned so
 * that the tone always lands at the same place in it, its own droop then the
 * same for all), repeatable to 0.1 dB, the same at two frequencies of the
 * 70 cm band and two mixer gains, and within 0.3 dB of a B210 measurement over the
 * cable. A digital filter: the same in every chip, so a constant here.
 *
 * TXCOMP_TAPS is its inverse up to 45 kHz (+-0.02 dB, the measurement plus
 * this filter), rolled off above it (-7 dB at 50, -55 dB at 55 kHz), a boost
 * of up to 7.9 dB near 45 kHz: a strong signal there can reach full scale.
 * Symmetric, real, 31 samples of delay. Used where a stream from outside
 * must come out as it was sent (linht-cari UL), after the DPD and before the
 * IQ and LO corrections. The modes do not need it (FM and M17 lose under
 * 0.2 dB within their band, TETRA about 0.6 dB at its edge).
 *
 * Header only, the functions are static: include it where it is used.
 */
#ifndef LINHT_TXCOMP_H
#define LINHT_TXCOMP_H

#include <complex.h>
#include <math.h>
#include <string.h>

#define TXCOMP_N 63
#define TXCOMP_DELAY 31

static const float TXCOMP_TAPS[TXCOMP_N] = {
    0.00052804f, -0.00109679f, 0.00127082f, -0.00043251f, -0.00168365f, 0.00452362f, -0.00661443f,
    0.00609850f, -0.00183006f, -0.00548620f, 0.01287679f, -0.01599406f, 0.01126327f, 0.00160703f,
    -0.01820057f, 0.03031304f, -0.02946109f, 0.01173449f, 0.01842120f, -0.04800751f, 0.06004808f,
    -0.04180350f, -0.00678971f, 0.06883828f, -0.11367293f, 0.10785863f, -0.03094425f, -0.10916188f,
    0.26446202f, -0.33180833f, 0.08914897f, 1.14821420f, 0.08914897f, -0.33180833f, 0.26446202f,
    -0.10916188f, -0.03094425f, 0.10785863f, -0.11367293f, 0.06883828f, -0.00678971f, -0.04180350f,
    0.06004808f, -0.04800751f, 0.01842120f, 0.01173449f, -0.02946109f, 0.03031304f, -0.01820057f,
    0.00160703f, 0.01126327f, -0.01599406f, 0.01287679f, -0.00548620f, -0.00183006f, 0.00609850f,
    -0.00661443f, 0.00452362f, -0.00168365f, -0.00043251f, 0.00127082f, -0.00109679f, 0.00052804f
};

struct txcomp {
    float complex hist[2 * TXCOMP_N]; /* doubled: a window without wrapping */
    int pos;
};

static inline void txcomp_init(struct txcomp *c)
{
    memset(c, 0, sizeof(*c));
}

/* one sample through the filter, TXCOMP_DELAY samples late */
static inline float complex txcomp_step(struct txcomp *c, float complex x)
{
    float complex acc = 0;

    c->hist[c->pos] = c->hist[c->pos + TXCOMP_N] = x;
    c->pos = (c->pos + 1) % TXCOMP_N;
    const float complex *w = c->hist + c->pos; /* oldest first */
    for (int k = 0; k < TXCOMP_N; k++)
        acc += TXCOMP_TAPS[k] * w[k];
    return acc;
}

/* the filter's gain at hz from the carrier, dB */
static inline double txcomp_gain_db(double hz)
{
    double a = 0;

    for (int k = 0; k < TXCOMP_N; k++)
        a += TXCOMP_TAPS[k] * cos(2 * M_PI * hz * (k - TXCOMP_DELAY) / 125000.0);
    return 20 * log10(fabs(a));
}

#endif
