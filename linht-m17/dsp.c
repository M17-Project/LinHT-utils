/* SPDX-License-Identifier: GPL-3.0-or-later */
/* linht-m17: filters and resamplers */
#include "dsp.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static void scale(float *h, int n, float gain)
{
    double s = 0;

    for (int i = 0; i < n; i++)
        s += h[i];
    for (int i = 0; i < n; i++)
        h[i] = (float)(h[i] * gain / s);
}

void dsp_lowpass(float *h, int n, float fc, float gain)
{
    double m = (n - 1) / 2.0;

    for (int i = 0; i < n; i++) {
        double t = i - m;
        double s = t == 0 ? 2 * fc : sin(2 * M_PI * fc * t) / (M_PI * t);
        double w = 0.54 - 0.46 * cos(2 * M_PI * i / (n - 1));
        h[i] = (float)(s * w);
    }
    scale(h, n, gain);
}

void dsp_rrc(float *h, int n, float sps, float alpha, float gain)
{
    double m = (n - 1) / 2.0;

    for (int i = 0; i < n; i++) {
        double t = (i - m) / sps; /* in symbols */
        double v;

        if (fabs(t) < 1e-9)
            v = 1 - alpha + 4 * alpha / M_PI;
        else if (fabs(fabs(4 * alpha * t) - 1) < 1e-9)
            v = alpha / sqrt(2) * ((1 + 2 / M_PI) * sin(M_PI / (4 * alpha)) +
                                   (1 - 2 / M_PI) * cos(M_PI / (4 * alpha)));
        else
            v = (sin(M_PI * t * (1 - alpha)) + 4 * alpha * t * cos(M_PI * t * (1 + alpha))) /
                (M_PI * t * (1 - (4 * alpha * t) * (4 * alpha * t)));
        h[i] = (float)v;
    }
    scale(h, n, gain);
}

int dsp_rs_init(struct dsp_rs *r, int L, int M, const float *proto, int n)
{
    memset(r, 0, sizeof(*r));
    r->L = L;
    r->M = M;
    r->K = (n + L - 1) / L;
    r->h = calloc((size_t)L * r->K, sizeof(float));
    r->hist = calloc(2 * (size_t)r->K, sizeof(float));
    if (!r->h || !r->hist)
        return -1;
    for (int p = 0; p < L; p++)
        for (int k = 0; k < r->K; k++)
            r->h[p * r->K + k] = p + k * L < n ? proto[p + k * L] : 0;
    return 0;
}

void dsp_rs_free(struct dsp_rs *r)
{
    free(r->h);
    free(r->hist);
    memset(r, 0, sizeof(*r));
}

int dsp_rs_push(struct dsp_rs *r, float x, float *out)
{
    int K = r->K, n = 0;
    const float *xs;

    r->hist[r->hp] = r->hist[r->hp + K] = x;
    r->hp = (r->hp + 1) % K;
    xs = &r->hist[r->hp + K - 1]; /* xs[-k] is the input k samples ago */
    while (r->t < r->L) {
        const float *h = &r->h[r->t * K];
        float y = 0;

        for (int k = 0; k < K; k++)
            y += h[k] * xs[-k];
        out[n++] = y;
        r->t += r->M;
    }
    r->t -= r->L;
    return n;
}

int dsp_cdec_init(struct dsp_cdec *d, int D, const float *h, int n)
{
    memset(d, 0, sizeof(*d));
    d->n = n;
    d->D = D;
    d->h = malloc(n * sizeof(float));
    d->hist = calloc(2 * (size_t)n, sizeof(float complex));
    if (!d->h || !d->hist)
        return -1;
    memcpy(d->h, h, n * sizeof(float));
    return 0;
}

void dsp_cdec_free(struct dsp_cdec *d)
{
    free(d->h);
    free(d->hist);
    memset(d, 0, sizeof(*d));
}

int dsp_cdec_push(struct dsp_cdec *d, float complex x, float complex *out)
{
    const float complex *xs;
    float re = 0, im = 0;

    d->hist[d->hp] = d->hist[d->hp + d->n] = x;
    d->hp = (d->hp + 1) % d->n;
    if (++d->cnt < d->D)
        return 0;
    d->cnt = 0;
    xs = &d->hist[d->hp + d->n - 1];
    for (int k = 0; k < d->n; k++) {
        re += d->h[k] * crealf(xs[-k]);
        im += d->h[k] * cimagf(xs[-k]);
    }
    *out = re + im * I;
    return 1;
}
