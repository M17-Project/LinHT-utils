/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rx_meter.h: the level of the received channel for the S-meter of
 * linht-menu. The programs push the I/Q samples of the SX1255 without its DC,
 * a 4th order low pass takes the channel out of them. Every 100 ms there is
 * a new mean: over 1000 independent samples of the noise, so it stands still.
 * The programs add the AGC's reduction and say it as "LEV dBFS".
 */
#ifndef LINHT_RX_METER_H
#define LINHT_RX_METER_H

#include <complex.h>
#include <math.h>
#include <stdbool.h>

#define RX_METER_S 0.1

struct rx_meter {
    float g[2], a1[2], a2[2]; /* two Butterworth sections, b = g, 2 g, g */
    float complex z1[2], z2[2];
    double sum;
    int n, every;
    float db; /* the last mean, dB of full scale */
};

/* fs: the sample rate, bw: the width of the channel, Hz (0: no filter) */
static inline void rx_meter_init(struct rx_meter *m, double fs, double bw)
{
    static const double q[2] = { 0.5412, 1.3066 };

    *m = (struct rx_meter){ .every = (int)(fs * RX_METER_S), .db = -150 };
    if (bw <= 0)
        return;
    for (int i = 0; i < 2; i++) {
        double w = 2 * M_PI * (bw / 2) / fs, al = sin(w) / (2 * q[i]), a0 = 1 + al;
        m->g[i] = (float)((1 - cos(w)) / 2 / a0);
        m->a1[i] = (float)(-2 * cos(w) / a0);
        m->a2[i] = (float)((1 - al) / a0);
    }
}

/* a sample, true: db is new */
static inline bool rx_meter_push(struct rx_meter *m, float complex x)
{
    if (m->g[0] > 0)
        for (int i = 0; i < 2; i++) {
            const float complex v = x * m->g[i], y = v + m->z1[i];
            m->z1[i] = 2 * v - m->a1[i] * y + m->z2[i];
            m->z2[i] = v - m->a2[i] * y;
            x = y;
        }
    m->sum += crealf(x) * crealf(x) + cimagf(x) * cimagf(x);
    if (++m->n < m->every)
        return false;
    m->db = (float)(10 * log10(m->sum / m->n + 1e-15));
    m->sum = 0;
    m->n = 0;
    return true;
}

#endif
