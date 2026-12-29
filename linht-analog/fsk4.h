/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fsk4.h: the demodulator of the 4FSK (and 2FSK) digital voice modes on
 * the FM discriminator of linht-analog, as that of dmr.h: the discriminator
 * through the matched filter of the mode (mfilt.h, set with fsk4_matched,
 * else averaged over a symbol), a frame sync found by its correlation coefficient
 * at the exact symbol spacing (every second sample, then sample by
 * sample near a peak), either polarity, the outer level and the offset
 * from the sync by least squares, the symbols read at the spacing of the
 * sync from there on. Mapping: +3 = dibit 01, +1 = 00, -1 = 10, -3 = 11
 * (in MMDVM's firmware the same, its sign the other way). For 2FSK (two
 * levels) a symbol is one bit: 1 for the positive level.
 */
#ifndef FSK4_H
#define FSK4_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "mfilt.h"

#define F4_BUF 8192    /* samples kept: a frame and more at 25 kS/s */
#define F4_PAT 4       /* syncs looked for at once */
#define F4_LEN 32      /* symbols of a sync at most */

struct fsk4 {
    double fs, sps;
    bool two;                    /* 2FSK */
    float buf[F4_BUF];
    int64_t n;
    float box[16], boxsum;
    int nbox, ibox;
    struct mfilt mf;             /* the matched filter of the mode, if set (fsk4_matched) */
    bool matched;
    int npat, len[F4_PAT];
    float tp[F4_PAT][F4_LEN], tmean[F4_PAT], tnorm[F4_PAT]; /* the syncs, their mean taken away */
    int si[F4_LEN];              /* where the sync symbols are behind the newest sample */
    float sw[F4_LEN];
    float min_r;
    float best, b_pol, b_lev, b_dc;
    double best_at, holdoff;
    float last_r, best_prev, best_next; /* the correlation around the peak (mf_peak) */
    int64_t last_n;
    int best_kind, best_age, fine;
    /* the last sync found */
    int kind;
    float pol, lev, dc;
    double at;                   /* the sample of its last symbol */
};

/* levels as +-1 and +-1/3: a sync from its dibits (2 bits each, the first
 * in the high bit of the first byte) or, 2FSK, its bits */
static inline void fsk4_pattern(struct fsk4 *f, int k, const uint8_t *bytes, int nsym)
{
    float m = 0, q = 0;
    for (int i = 0; i < nsym; i++) {
        float v;
        if (f->two) {
            v = bytes[i / 8] >> (7 - i % 8) & 1 ? 1.0f : -1.0f;
        } else {
            int d = bytes[i / 4] >> (6 - 2 * (i % 4)) & 3;
            v = d == 1 ? 1.0f : d == 0 ? 1.0f / 3 : d == 2 ? -1.0f / 3 : -1.0f;
        }
        f->tp[k][i] = v;
        m += v;
    }
    m /= nsym;
    for (int i = 0; i < nsym; i++) {
        f->tp[k][i] -= m;
        q += f->tp[k][i] * f->tp[k][i];
    }
    f->len[k] = nsym;
    f->tmean[k] = m;
    f->tnorm[k] = sqrtf(q);
}

/* all syncs as long as the first */
static inline void fsk4_init(struct fsk4 *f, double fs, double baud, bool two, float min_r)
{
    memset(f, 0, sizeof(*f));
    f->fs = fs;
    f->sps = fs / baud;
    f->two = two;
    f->min_r = min_r;
    f->nbox = (int)lround(f->sps);
    if (f->nbox > 16)
        f->nbox = 16;
    for (int k = 0; k < F4_LEN; k++) {
        double off = (F4_LEN - 1 - k) * f->sps;
        int i = (int)floor(off);
        f->si[k] = i;
        f->sw[k] = (float)(1 - (off - i));
    }
}

static inline float fsk4_at(const struct fsk4 *f, double t)
{
    int64_t i = (int64_t)floor(t);
    float x = (float)(t - (double)i);
    float a = f->buf[(uint64_t)i % F4_BUF], b = f->buf[(uint64_t)(i + 1) % F4_BUF];
    return a + x * (b - a);
}

/* a sync's symbol: 0..3 (dibit) or 0..1 (bit) */
static inline uint8_t fsk4_sym(const struct fsk4 *f, double t, float pol, float lev, float dc)
{
    float v = (fsk4_at(f, t) - dc) * pol;
    if (f->two)
        return v > 0;
    return v > lev * 2 / 3 ? 1 : v > 0 ? 0 : v > -lev * 2 / 3 ? 2 : 3;
}

/* n symbols from k0 symbols after the last sync symbol at "at", as bits
 * (two per symbol in 4FSK) */
static inline void fsk4_bits(const struct fsk4 *f, double at, int k0, int n, float pol, float lev, float dc,
                             uint8_t *bits)
{
    for (int i = 0; i < n; i++) {
        uint8_t s = fsk4_sym(f, at + (k0 + i) * f->sps, pol, lev, dc);
        if (f->two) {
            bits[i] = s;
        } else {
            bits[2 * i] = s >> 1;
            bits[2 * i + 1] = s & 1;
        }
    }
}

/* the newest sample there is */
static inline double fsk4_now(const struct fsk4 *f)
{
    return (double)(f->n - 1);
}

/* one discriminator sample: true when a sync was found (kind, pol, lev,
 * dc, at) */
/* the mode's matched filter (mfilt.h) in place of the average over a symbol */
static inline void fsk4_matched(struct fsk4 *f, int kind)
{
#ifdef MF_OFF /* the average, for comparisons */
    (void)kind;
    return;
#endif
    mf_init(&f->mf, kind, f->fs, f->fs / f->sps);
    f->matched = true;
}

static inline bool fsk4_push(struct fsk4 *f, float x)
{
    if (f->matched) {
        f->buf[(uint64_t)f->n % F4_BUF] = mf_push(&f->mf, x);
    } else {
        f->boxsum += x - f->box[f->ibox];
        f->box[f->ibox] = x;
        f->ibox = (f->ibox + 1) % f->nbox;
        f->buf[(uint64_t)f->n % F4_BUF] = f->boxsum / f->nbox;
    }
    double now = (double)f->n;
    f->n++;
    bool look = f->fine > 0 || !(f->n & 1);
    if (f->fine > 0)
        f->fine--;
    if (!look || f->n < (int64_t)((F4_LEN + 4) * f->sps) || now < f->holdoff)
        return false;
    float v[F4_LEN];
    int L = f->len[0];
    for (int k = F4_LEN - L; k < F4_LEN; k++) {
        float a = f->buf[(uint64_t)(f->n - 2 - f->si[k]) % F4_BUF], b = f->buf[(uint64_t)(f->n - 1 - f->si[k]) % F4_BUF];
        v[k] = a + f->sw[k] * (b - a);
    }
    float *w = v + F4_LEN - L, sv = 0, q = 0;
    for (int k = 0; k < L; k++)
        sv += w[k];
    float mean = sv / L;
    for (int k = 0; k < L; k++) {
        w[k] -= mean;
        q += w[k] * w[k];
    }
    int bk = -1;
    float bn = 0, br = 0;
    for (int p = 0; p < f->npat && q > 1e-12f; p++) {
        float c = 0;
        for (int k = 0; k < L; k++)
            c += f->tp[p][k] * w[k];
        float r = c / (f->tnorm[p] * sqrtf(q));
        if (fabsf(r) > fabsf(br))
            br = r, bn = c, bk = p;
    }
    float a = fabsf(br);
    const bool cont = f->last_n == f->n - 1; /* the sample before was looked at too */
    const float before = cont ? f->last_r : -1;
    f->last_r = a;
    f->last_n = f->n;
    if (a > f->min_r - 0.15f)
        f->fine = 8;
    if (a > f->min_r && a > f->best) {
        f->best_prev = before;
        f->best_next = -1;
        float l = bn / (f->tnorm[bk] * f->tnorm[bk]); /* signed: the polarity */
        f->best = a;
        f->best_at = now;
        f->best_kind = bk;
        f->b_pol = l > 0 ? 1.0f : -1.0f;
        f->b_lev = fabsf(l);
        f->b_dc = mean - l * f->tmean[bk];
        f->best_age = 0;
        return false;
    }
    if (f->best > 0 && now == f->best_at + 1)
        f->best_next = a;
    if (f->best > 0 && ++f->best_age > 3) {
        f->best_at += mf_peak(f->best_prev, f->best, f->best_next);
        f->kind = f->best_kind;
        f->pol = f->b_pol;
        f->lev = f->b_lev;
        f->dc = f->b_dc;
        f->at = f->best_at;
        f->best = 0;
        f->holdoff = f->best_at + 10 * f->sps;
        return true;
    }
    return false;
}

#endif
