/* SPDX-License-Identifier: GPL-3.0-or-later */
/* RS41 demodulator, see rs41_dem.h */
#include "rs41_dem.h"

#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define SYNC_BITS (8 * RS41_SYNC_LEN)
#define MAX_BITS (8 * RS41_EXT_LEN)
#define SYNC_MIN 0.75f /* normalised correlation that counts as the sync word */

struct rs41_dem {
    double fs, sps;
    rs41_frame_cb cb;
    void *user;
    /* channel low pass */
    float *taps;
    float complex *hist;
    int ntap, hpos;
    float complex prev;
    /* the bit long moving average */
    float *ma;
    int malen, mapos;
    double masum;
    /* its output, buf[i] is sample number base + i */
    float *buf;
    long base, n;
    int len, cap;
    float tmpl[SYNC_BITS];
    /* the sync word: the best place near a hit, and the frame being read */
    float best;
    long best_at, best_dc_at;
    float best_dc;
    int best_pol;
    bool pending;
    double t0; /* sample time of bit 0 of the frame (the first sync bit) */
    int pol;
    float dc;
    long quiet_until; /* no new sync word before */
    unsigned found, bad;
};

struct rs41_dem *rs41_dem_new(double fs, rs41_frame_cb cb, void *user)
{
    struct rs41_dem *d = calloc(1, sizeof(*d));
    double fc = 9000.0 / fs; /* cutoff: a sonde +-6 kHz off still passes */

    if (!d)
        return NULL;
    d->fs = fs;
    d->sps = fs / RS41_BAUD;
    d->cb = cb;
    d->user = user;
    d->ntap = ((int)(8 * fs / 10000)) | 1;
    d->taps = calloc((size_t)d->ntap, sizeof(*d->taps));
    d->hist = calloc((size_t)d->ntap, sizeof(*d->hist));
    d->malen = (int)lround(d->sps);
    d->ma = calloc((size_t)d->malen, sizeof(*d->ma));
    d->cap = (int)((MAX_BITS + 2 * SYNC_BITS) * d->sps) + 4096;
    d->buf = calloc((size_t)d->cap, sizeof(*d->buf));
    if (!d->taps || !d->hist || !d->ma || !d->buf) {
        rs41_dem_free(d);
        return NULL;
    }
    double sum = 0;
    for (int i = 0; i < d->ntap; i++) { /* windowed sinc, Hamming */
        double t = i - (d->ntap - 1) / 2.0;
        double v = t == 0 ? 2 * fc : sin(2 * M_PI * fc * t) / (M_PI * t);
        v *= 0.54 - 0.46 * cos(2 * M_PI * i / (d->ntap - 1));
        d->taps[i] = (float)v;
        sum += v;
    }
    for (int i = 0; i < d->ntap; i++)
        d->taps[i] /= (float)sum;
    /* the sync word as sent, least significant bit first, 1 = +1 */
    for (int i = 0; i < SYNC_BITS; i++)
        d->tmpl[i] = (rs41_sync[i / 8] >> (i % 8)) & 1 ? 1.f : -1.f;
    return d;
}

void rs41_dem_free(struct rs41_dem *d)
{
    if (!d)
        return;
    free(d->taps);
    free(d->hist);
    free(d->ma);
    free(d->buf);
    free(d);
}

void rs41_dem_counts(const struct rs41_dem *d, unsigned *found, unsigned *bad)
{
    *found = d->found;
    *bad = d->bad;
}

static float at(const struct rs41_dem *d, double t)
{
    long i = (long)floor(t);
    double f = t - i;
    long k = i - d->base;

    if (k < 0 || k + 1 >= d->len)
        return 0;
    return (float)(d->buf[k] + f * (d->buf[k + 1] - d->buf[k]));
}

/* the frame from t0 on: bits, bytes, descrambling, Reed-Solomon, blocks */
static void read_frame(struct rs41_dem *d)
{
    uint8_t f[RS41_EXT_LEN];
    struct rs41_info info;

    memset(f, 0, sizeof(f));
    for (int b = 0; b < MAX_BITS; b++)
        if ((at(d, d->t0 + b * d->sps) - d->dc) * d->pol > 0)
            f[b / 8] |= (uint8_t)(1 << (b % 8));
    rs41_scramble(f, RS41_EXT_LEN);
    d->found++;
    /* the type byte can be damaged: try the length it names first */
    int len = rs41_frame_len(f), n = -1;
    uint8_t g[RS41_EXT_LEN];
    for (int tries = 0; tries < 2 && n < 0; tries++) {
        int l = tries == 0 ? (len ? len : RS41_STD_LEN)
                           : (len == RS41_EXT_LEN ? RS41_STD_LEN : RS41_EXT_LEN);
        memcpy(g, f, sizeof(g));
        if ((n = rs41_correct(g, l)) >= 0)
            len = l;
    }
    if (n < 0) {
        d->bad++;
        return;
    }
    memset(&info, 0, sizeof(info));
    info.fixed = n;
    rs41_parse(g, len, &info);
    if (d->cb)
        d->cb(d->user, g, len, &info, d->dc);
}

static void sample(struct rs41_dem *d, float v)
{
    const int span = (int)lround((SYNC_BITS - 1) * d->sps);

    if (d->len == d->cap) { /* keep what a sync word and a frame need */
        long keep = d->n - span - 2;
        if (d->pending && (long)d->t0 - 2 < keep)
            keep = (long)d->t0 - 2;
        int drop = (int)(keep - d->base);
        if (drop <= 0)
            drop = d->len / 2; /* cannot happen with cap: last resort */
        memmove(d->buf, d->buf + drop, (size_t)(d->len - drop) * sizeof(*d->buf));
        d->len -= drop;
        d->base += drop;
    }
    d->buf[d->len++] = v;
    long n = d->n++;

    if (d->pending && n > d->t0 + (MAX_BITS + 1) * d->sps) {
        read_frame(d);
        d->pending = false;
    }
    if (n < d->quiet_until || n - d->base < span)
        return;
    /* the sync word ending at n: 64 bits one bit apart, without their mean */
    float v64[SYNC_BITS], m = 0, c = 0, e = 0;
    for (int k = 0; k < SYNC_BITS; k++) {
        v64[k] = d->buf[n - d->base - (long)lround((SYNC_BITS - 1 - k) * d->sps)];
        m += v64[k];
    }
    m /= SYNC_BITS;
    for (int k = 0; k < SYNC_BITS; k++) {
        c += d->tmpl[k] * (v64[k] - m);
        e += fabsf(v64[k] - m);
    }
    float r = e > 0 ? c / e : 0;
    if (fabsf(r) >= SYNC_MIN && fabsf(r) > d->best) {
        /* the centre: the sync word has 25 ones of 64, its plain mean is
         * off by about a fifth of the deviation. Fit v = dc + dev * tmpl. */
        float tm = 0, stt = 0, stv = 0;
        for (int k = 0; k < SYNC_BITS; k++)
            tm += d->tmpl[k];
        tm /= SYNC_BITS;
        for (int k = 0; k < SYNC_BITS; k++) {
            stt += (d->tmpl[k] - tm) * (d->tmpl[k] - tm);
            stv += (d->tmpl[k] - tm) * (v64[k] - m);
        }
        d->best = fabsf(r);
        d->best_at = n;
        d->best_dc = m - stv / stt * tm;
        d->best_pol = r > 0 ? 1 : -1;
    }
    /* the best place within a bit after the first hit */
    if (d->best > 0 && n - d->best_at > d->sps) {
        if (!d->pending) {
            d->pending = true;
            d->t0 = d->best_at - (SYNC_BITS - 1) * d->sps;
            d->pol = d->best_pol;
            d->dc = d->best_dc;
            /* the next frame starts after this one at the earliest */
            d->quiet_until = (long)(d->t0 + 8 * RS41_STD_LEN * d->sps);
        }
        d->best = 0;
    }
}

void rs41_dem_push(struct rs41_dem *d, const float complex *x, int n)
{
    const float k = (float)(d->fs / (2 * M_PI));

    for (int i = 0; i < n; i++) {
        float complex y = 0;
        d->hist[d->hpos] = x[i];
        for (int t = 0, p = d->hpos; t < d->ntap; t++) {
            y += d->taps[t] * d->hist[p];
            if (--p < 0)
                p = d->ntap - 1;
        }
        if (++d->hpos == d->ntap)
            d->hpos = 0;
        float hz = cargf(y * conjf(d->prev)) * k; /* instantaneous frequency */
        d->prev = y;
        d->masum += hz - d->ma[d->mapos];
        d->ma[d->mapos] = hz;
        if (++d->mapos == d->malen)
            d->mapos = 0;
        sample(d, (float)(d->masum / d->malen));
    }
}
