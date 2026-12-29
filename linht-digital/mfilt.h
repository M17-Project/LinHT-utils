/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * mfilt.h: the matched filters of the digital voice modes, on the FM
 * discriminator, in place of an average over a symbol. As the transmitters
 * shape the frequency (the MMDVM firmware of G4KLX, the specifications):
 *   DMR, YSF, dPMR  root raised cosine, roll-off 0.2: with the transmitter's
 *                   own a raised cosine, no intersymbol interference
 *   NXDN            the same times x / sin x (x = pi f T): its transmitter
 *                   adds a sinc (sin x / x) after the root raised cosine
 *   D-STAR          (Gaussian, BT 0.5, as MMDVM; not used: dstar.h keeps the
 *                   average over a symbol, it decoded more headers, see there)
 * The taps are worked out at the start for the sample rate in use, from the
 * frequency response (the root raised cosine and NXDN) or the pulse
 * (Gaussian), over +-4 symbols (Gaussian +-2), with a Hamming window, their
 * sum 1: a constant input (the frequency offset) comes out the same.
 * The delay is the same for all symbols, half the filter.
 * The input is limited to MF_CLIP first (the discriminator in units of
 * 2.5 kHz, linht-analog's): between the bursts of a DMR mobile there is no
 * carrier, the discriminator is noise up to +-5, and a filter over several
 * symbols spread it into the first and last symbols of the bursts.
 */
#ifndef MFILT_H
#define MFILT_H

#include <math.h>
#include <string.h>

#define MF_MAX 128 /* taps at most: 2400 Bd at 25 kS/s takes 85 */
#define MF_CLIP 1.6f /* 4 kHz: above every mode with its overshoot and a frequency error (DMR 0.78 outer) */

enum { MF_NONE, MF_RRC, MF_RRC_ISINC, MF_GAUSS };

struct mfilt {
    int n, i;                /* taps, where the next sample goes */
    float h[MF_MAX];
    float z[2 * MF_MAX];     /* the samples twice: one straight run for the sum */
};

/* the root raised cosine (roll-off a) at f (Hz) for symbol time t */
static inline double mf_rrc(double f, double t, double a)
{
    double x = fabs(f) * t;
    if (x <= (1 - a) / 2)
        return 1;
    if (x > (1 + a) / 2)
        return 0;
    return sqrt(0.5 * (1 + cos(M_PI / a * (x - (1 - a) / 2))));
}

static inline void mf_init(struct mfilt *m, int kind, double fs, double baud)
{
    const double t = 1 / baud, sps = fs / baud;
    int half = (int)ceil((kind == MF_GAUSS ? 2 : 4) * sps);
    double h[MF_MAX], sum = 0;

    if (2 * half + 1 > MF_MAX) /* not with the rates in use */
        half = (MF_MAX - 1) / 2;
    memset(m, 0, sizeof(*m));
    m->n = 2 * half + 1;
    for (int k = -half; k <= half; k++) {
        double v = 0;
        if (kind == MF_GAUSS) {
            const double s = sqrt(log(2.0)) / (2 * M_PI * 0.5) * sps; /* BT 0.5, in samples */
            v = exp(-0.5 * k * k / (s * s));
        } else { /* the inverse Fourier transform of the response, by the midpoint rule */
            const double fmax = 0.6 * baud;  /* (1 + 0.2) / 2T: nothing above */
            const int steps = 600;
            for (int j = 0; j < steps; j++) {
                double f = (j + 0.5) * fmax / steps, r = mf_rrc(f, t, 0.2);
                if (kind == MF_RRC_ISINC) {
                    double x = M_PI * f * t;
                    r *= x / sin(x);
                }
                v += r * cos(2 * M_PI * f * k / fs);
            }
            v *= 0.54 + 0.46 * cos(M_PI * k / (half + 1)); /* Hamming */
        }
        h[k + half] = v;
        sum += v;
    }
    for (int k = 0; k < m->n; k++)
        m->h[k] = (float)(h[k] / sum);
}

/* where between samples a correlation peaks: the parabola through the
 * peak (b) and the samples before (p) and after (n), -0.5 to +0.5 samples.
 * With a matched filter the eye is narrow: a sample is a fifth of a symbol
 * at 4800 Bd. p or n below 0: not known, no correction */
static inline double mf_peak(float p, float b, float n)
{
    if (p < 0 || n < 0)
        return 0;
    float den = p - 2 * b + n;
    if (den >= 0)
        return 0;
    double o = 0.5 * (p - n) / den;
    return o > 0.5 ? 0.5 : o < -0.5 ? -0.5 : o;
}

/* one sample in, the filtered one out */
static inline float mf_push(struct mfilt *m, float x)
{
    x = x > MF_CLIP ? MF_CLIP : x < -MF_CLIP ? -MF_CLIP : x;
    m->z[m->i] = m->z[m->i + m->n] = x;
    m->i = (m->i + 1) % m->n;
    const float *z = m->z + m->i; /* the oldest first */
    float y = 0;
    for (int k = 0; k < m->n; k++)
        y += m->h[k] * z[k];
    return y;
}

#endif
