/* SPDX-License-Identifier: GPL-3.0-or-later */
/* linht-m17: filters and resamplers */
#ifndef LINHT_M17_DSP_H
#define LINHT_M17_DSP_H

#include <complex.h>

/* windowed-sinc low pass (Hamming), cutoff fc relative to the sample rate,
 * scaled to a DC gain of gain */
void dsp_lowpass(float *h, int n, float fc, float gain);

/* root raised cosine of n taps, sps samples per symbol, roll-off alpha,
 * scaled to a DC gain of gain */
void dsp_rrc(float *h, int n, float sps, float alpha, float gain);

/* rational polyphase resampler for real samples: L up, M down, the
 * prototype filter runs at L times the input rate */
struct dsp_rs {
    int L, M, K; /* K taps per phase */
    float *h;    /* by phase: h[p * K + k] */
    float *hist; /* 2 * K, the newest sample at hist[hp + K - 1] */
    int hp, t;
};

int dsp_rs_init(struct dsp_rs *r, int L, int M, const float *proto, int n);
void dsp_rs_free(struct dsp_rs *r);
/* one input sample, returns the outputs written (at most L / M + 1) */
int dsp_rs_push(struct dsp_rs *r, float x, float *out);

/* decimating FIR for complex samples */
struct dsp_cdec {
    int n, D, cnt, hp;
    float *h;
    float complex *hist; /* 2 * n */
};

int dsp_cdec_init(struct dsp_cdec *d, int D, const float *h, int n);
void dsp_cdec_free(struct dsp_cdec *d);
/* one input sample, true when *out has a new output */
int dsp_cdec_push(struct dsp_cdec *d, float complex x, float complex *out);

#endif
