/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gtcrn.c: see gtcrn.h. Weights in gtcrn_weights.h, batch norm is folded into
 * the convolutions there (export.py). Tensors are [channel][bin]. */
/* sums in any order and no NaN: lets the compiler use the vector unit */
#pragma GCC optimize("O3", "fast-math")

#include "gtcrn.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gtcrn_weights.h"

#define NF 257  /* bins of the FFT */
#define LOW 65  /* of them kept as they are, the rest goes into 64 bands */
#define NB 129  /* bands */
#define F1 65
#define F2 33
#define CH 16

struct gtcrn {
    float ov_in[GTCRN_N], ov_out[GTCRN_N];
    float win[512], cs[256], sn[256];
    float hist[2][3][16][10][F2 + 2]; /* encoder, decoder: depthwise, 2 x dilation frames */
    int pos[2][3];
    float tra[2][3][16];
    float inter[2][F2][16];
};

/* ---- functions that the compiler can vectorize ------------------------------- */

static inline float fexp(float x)
{
    union { float f; int i; } u;
    float f;
    int n;

    x = x < -80 ? -80 : x > 80 ? 80 : x;
    x *= 1.44269504f;
    n = (int)(x + 127.5f) - 127; /* x > -127 */
    f = (x - (float)n) * 0.693147181f;
    f = 1 + f * (1 + f * (0.5f + f * (0.166666667f + f * (0.0416666667f + f * (0.00833333333f + f * 0.00138888889f)))));
    u.i = (n + 127) << 23;
    return f * u.f;
}

static void vsig(float *x, int n)
{
    for (int i = 0; i < n; i++)
        x[i] = 1 / (1 + fexp(-x[i]));
}

static void vtanh(float *x, int n)
{
    for (int i = 0; i < n; i++)
        x[i] = 1 - 2 / (1 + fexp(2 * x[i]));
}

static inline void axpy(float *restrict y, const float *restrict x, float a, int n)
{
    for (int i = 0; i < n; i++)
        y[i] += a * x[i];
}

static void prelu(float *x, float a, int n)
{
    for (int i = 0; i < n; i++)
        x[i] = x[i] < 0 ? a * x[i] : x[i];
}

/* y = W x + b, W [out][in] */
static inline void linear(float *restrict y, const float *restrict w, const float *restrict b,
                          const float *restrict x, int out, int in)
{
    for (int o = 0; o < out; o++) {
        float s = b[o];
        for (int i = 0; i < in; i++)
            s += w[o * in + i] * x[i];
        y[o] = s;
    }
}

/* one step of a GRU (PyTorch: reset, update, new). The weights are stored by
 * input: wi [in][3 * hid], wh [hid][3 * hid], b the sum of both biases but
 * the part of the new state from the hidden one, which is in bn */
static inline void gru(float *restrict h, const float *restrict x, const float *restrict wi,
                       const float *restrict wh, const float *restrict b,
                       const float *restrict bn, int in, int hid)
{
    float a[48], r[48], *n = a + 2 * hid;

    for (int k = 0; k < 3 * hid; k++)
        a[k] = b[k];
    for (int i = 0; i < in; i++)
        for (int k = 0; k < 3 * hid; k++)
            a[k] += wi[i * 3 * hid + k] * x[i];
    for (int k = 0; k < hid; k++) {
        r[k] = 0;
        r[hid + k] = 0;
        r[2 * hid + k] = bn[k];
    }
    for (int i = 0; i < hid; i++)
        for (int k = 0; k < 3 * hid; k++)
            r[k] += wh[i * 3 * hid + k] * h[i];
    for (int k = 0; k < 2 * hid; k++)
        a[k] += r[k];
    vsig(a, 2 * hid);
    for (int k = 0; k < hid; k++)
        n[k] += a[k] * r[2 * hid + k];
    vtanh(n, hid);
    for (int k = 0; k < hid; k++)
        h[k] = (1 - a[hid + k]) * n[k] + a[hid + k] * h[k];
}

/* ---- FFT of 512, complex, in place --------------------------------------------- */

static void fft(const struct gtcrn *g, float *re, float *im)
{
    for (int i = 1, j = 0; i < 512; i++) {
        int b = 256;
        for (; j & b; b >>= 1)
            j ^= b;
        j ^= b;
        if (i < j) {
            float t = re[i];
            re[i] = re[j];
            re[j] = t;
            t = im[i];
            im[i] = im[j];
            im[j] = t;
        }
    }
    for (int len = 2, st = 256; len <= 512; len <<= 1, st >>= 1)
        for (int a = 0; a < 512; a += len)
            for (int k = 0; k < len / 2; k++) {
                const int p = a + k, q = p + len / 2;
                const float c = g->cs[k * st], s = g->sn[k * st];
                const float x = re[q] * c + im[q] * s, y = im[q] * c - re[q] * s;
                re[q] = re[p] - x;
                im[q] = im[p] - y;
                re[p] += x;
                im[p] += y;
            }
}

/* ---- layers ------------------------------------------------------------------------ */

/* grouped convolution over the bins, kernel 5, stride 2, padding 2 */
static void conv5(float *restrict y, const float *restrict x, const float *restrict w,
                  const float *restrict b, int in, int out, int groups, int nin, int nout)
{
    float pad[NB + 4], even[NB], odd[NB];
    const int gi = in / groups, go = out / groups;

    for (int o = 0; o < out; o++)
        for (int f = 0; f < nout; f++)
            y[o * nout + f] = b[o];
    for (int i = 0; i < in; i++) {
        const int q = i / gi;

        memset(pad, 0, sizeof(pad));
        memcpy(pad + 2, x + i * nin, (size_t)nin * sizeof(float));
        for (int f = 0; f < nout + 2; f++)
            even[f] = pad[2 * f];
        for (int f = 0; f < nout + 1; f++)
            odd[f] = pad[2 * f + 1];
        for (int o = q * go; o < (q + 1) * go; o++) {
            const float *k = w + (o * gi + i % gi) * 5;
            float *d = y + o * nout;
            for (int f = 0; f < nout; f++)
                d[f] += k[0] * even[f] + k[1] * odd[f] + k[2] * even[f + 1] +
                        k[3] * odd[f + 1] + k[4] * even[f + 2];
        }
    }
}

/* the transposed one, weights [in][out / groups][5] */
static void deconv5(float *restrict y, const float *restrict x, const float *restrict w,
                    const float *restrict b, int in, int out, int groups, int nin, int nout)
{
    const int gi = in / groups, go = out / groups;
    float ev[NB], od[NB];

    for (int o = 0; o < out; o++) {
        const int q = o / go;
        float *d = y + o * nout;

        memset(ev, 0, sizeof(ev)); /* y[2f] and y[2f + 1], each shifted by one */
        memset(od, 0, sizeof(od));
        for (int i = q * gi; i < (q + 1) * gi; i++) {
            const float *k = w + (i * go + o % go) * 5, *s = x + i * nin;
            axpy(ev, s, k[0], nin);
            axpy(ev + 1, s, k[2], nin);
            axpy(ev + 2, s, k[4], nin);
            axpy(od, s, k[1], nin);
            axpy(od + 1, s, k[3], nin);
        }
        for (int f = 0; f < nout; f++)
            d[f] = b[o] + (f & 1 ? od[f / 2 + 1] : ev[f / 2 + 1]);
    }
}

struct gtw {
    const float *w1, *b1, *w2, *b2, *w3, *b3, *gi, *gh, *gb, *gn, *fw, *fb;
    float p1, p2;
    int dil;
};

static const struct gtw enc[3] = {
    GTCRN_ENC
}, dec[3] = {
    GTCRN_DEC
};

static void gtconv(struct gtcrn *g, int side, int n, const struct gtw *w, float x[CH][F2])
{
    float in[8][F2 + 2], a[CH][F2], d[CH][F2], h[8][F2], at[8], zt[8], old[8][F2];
    const int len = 2 * w->dil, pos = g->pos[side][n];
    const int p2 = pos, p1 = (pos + w->dil) % len; /* the frames 2 and 1 dilations ago */

    memset(in, 0, sizeof(in));
    for (int c = 0; c < 8; c++) {
        memcpy(&in[c][1], x[c], sizeof(x[c]));
        memcpy(old[c], x[c + 8], sizeof(old[c]));
    }
    for (int o = 0; o < CH; o++) {
        for (int f = 0; f < F2; f++)
            a[o][f] = w->b1[o];
        for (int c = 0; c < 8; c++) {
            const float *k = w->w1 + (o * 8 + c) * 3, *s = in[c];
            for (int f = 0; f < F2; f++)
                a[o][f] += k[0] * s[f] + k[1] * s[f + 1] + k[2] * s[f + 2];
        }
        prelu(a[o], w->p1, F2);
        /* depthwise over 3 frames and 3 bins */
        const float *k = w->w2 + o * 9, *t0 = g->hist[side][n][o][p2], *t1 = g->hist[side][n][o][p1];
        float cur[F2 + 2] = { 0 };
        memcpy(&cur[1], a[o], sizeof(a[o]));
        for (int f = 0; f < F2; f++)
            d[o][f] = w->b2[o] + k[0] * t0[f] + k[1] * t0[f + 1] + k[2] * t0[f + 2] +
                      k[3] * t1[f] + k[4] * t1[f + 1] + k[5] * t1[f + 2] +
                      k[6] * cur[f] + k[7] * cur[f + 1] + k[8] * cur[f + 2];
        memcpy(g->hist[side][n][o][pos], cur, sizeof(cur));
        prelu(d[o], w->p2, F2);
    }
    g->pos[side][n] = (pos + 1) % len;
    for (int o = 0; o < 8; o++) {
        float s = 0;
        for (int f = 0; f < F2; f++)
            h[o][f] = w->b3[o];
        for (int c = 0; c < CH; c++)
            axpy(h[o], d[c], w->w3[o * CH + c], F2);
        for (int f = 0; f < F2; f++)
            s += h[o][f] * h[o][f];
        zt[o] = s / F2;
    }
    gru(g->tra[side][n], zt, w->gi, w->gh, w->gb, w->gn, 8, 16);
    linear(at, w->fw, w->fb, g->tra[side][n], 8, 16);
    vsig(at, 8);
    for (int o = 0; o < 8; o++)
        for (int f = 0; f < F2; f++) {
            x[2 * o][f] = h[o][f] * at[o];
            x[2 * o + 1][f] = old[o][f];
        }
}

/* over all F2 x CH values together */
static void layernorm(float *restrict x, const float *restrict gain, const float *restrict off)
{
    float m = 0, v = 0;

    for (int i = 0; i < F2 * CH; i++)
        m += x[i];
    m /= F2 * CH;
    for (int i = 0; i < F2 * CH; i++)
        v += (x[i] - m) * (x[i] - m);
    v = 1 / sqrtf(v / (F2 * CH) + 1e-8f);
    for (int i = 0; i < F2 * CH; i++)
        x[i] = (x[i] - m) * v * gain[i] + off[i];
}

struct dpw {
    const float *ri[4], *rh[4], *rb[4], *rn[4]; /* over the bins: group 1 up, down, group 2 up, down */
    const float *ti[2], *th[2], *tb[2], *tn[2]; /* over the time: group 1, 2 */
    const float *f1w, *f1b, *l1w, *l1b, *f2w, *f2b, *l2w, *l2b;
};

static const struct dpw dp[2] = {
    GTCRN_DP
};

static void dprnn(struct gtcrn *g, int n, const struct dpw *w, float x[CH][F2])
{
    float t[F2][CH], y[F2][CH], z[F2][CH];

    for (int f = 0; f < F2; f++)
        for (int c = 0; c < CH; c++)
            t[f][c] = x[c][f];
    for (int q = 0; q < 2; q++)
        for (int dir = 0; dir < 2; dir++) {
            const int k = 2 * q + dir;
            float h[4] = { 0 };
            for (int s = 0; s < F2; s++) {
                const int f = dir ? F2 - 1 - s : s;
                gru(h, &t[f][8 * q], w->ri[k], w->rh[k], w->rb[k], w->rn[k], 8, 4);
                memcpy(&y[f][8 * q + 4 * dir], h, sizeof(h));
            }
        }
    for (int f = 0; f < F2; f++)
        linear(z[f], w->f1w, w->f1b, y[f], CH, CH);
    layernorm(&z[0][0], w->l1w, w->l1b);
    for (int f = 0; f < F2; f++) {
        for (int c = 0; c < CH; c++)
            t[f][c] += z[f][c];
        for (int q = 0; q < 2; q++)
            gru(&g->inter[n][f][8 * q], &t[f][8 * q], w->ti[q], w->th[q], w->tb[q], w->tn[q], 8, 8);
        linear(z[f], w->f2w, w->f2b, g->inter[n][f], CH, CH);
    }
    layernorm(&z[0][0], w->l2w, w->l2b);
    for (int f = 0; f < F2; f++)
        for (int c = 0; c < CH; c++)
            x[c][f] = t[f][c] + z[f][c];
}

static void add(float *restrict y, const float *restrict x, int n)
{
    for (int i = 0; i < n; i++)
        y[i] += x[i];
}

/* the spectrum of one frame to the mask */
static void net(struct gtcrn *g, const float *re, const float *im, float *mr, float *mi)
{
    float in[3][NF], b[3][NB + 2], sfe[9][NB], e0[CH][F1], e1[CH][F2], e[3][CH][F2], x[CH][F2];
    float d3[CH][F1], m[2][NB];

    for (int f = 0; f < NF; f++) {
        in[0][f] = sqrtf(re[f] * re[f] + im[f] * im[f] + 1e-12f);
        in[1][f] = re[f];
        in[2][f] = im[f];
    }
    memset(b, 0, sizeof(b));
    for (int c = 0; c < 3; c++) {
        memcpy(&b[c][1], in[c], LOW * sizeof(float));
        for (int k = 0; k < 64; k++) {
            const int lo = erb_range[k][0], hi = erb_range[k][1];
            float s = 0;
            for (int f = lo; f < hi; f++)
                s += w_erb[k * 192 + f] * in[c][LOW + f];
            b[c][1 + LOW + k] = s;
        }
        for (int k = 0; k < 3; k++)
            memcpy(sfe[3 * c + k], &b[c][k], sizeof(sfe[0]));
    }
    conv5(e0[0], sfe[0], w_e0, b_e0, 9, CH, 1, NB, F1);
    prelu(e0[0], p_e0, CH * F1);
    conv5(e1[0], e0[0], w_e1, b_e1, CH, CH, 2, F1, F2);
    prelu(e1[0], p_e1, CH * F2);
    memcpy(x, e1, sizeof(x));
    for (int i = 0; i < 3; i++) {
        gtconv(g, 0, i, &enc[i], x);
        memcpy(e[i], x, sizeof(x));
    }
    dprnn(g, 0, &dp[0], x);
    dprnn(g, 1, &dp[1], x);
    for (int i = 0; i < 3; i++) {
        add(x[0], e[2 - i][0], CH * F2);
        gtconv(g, 1, i, &dec[i], x);
    }
    add(x[0], e1[0], CH * F2);
    deconv5(d3[0], x[0], w_d3, b_d3, CH, CH, 2, F2, F1);
    prelu(d3[0], p_d3, CH * F1);
    add(d3[0], e0[0], CH * F1);
    deconv5(m[0], d3[0], w_d4, b_d4, CH, 2, 1, F1, NB);
    vtanh(m[0], 2 * NB);
    for (int c = 0; c < 2; c++) {
        float *o = c ? mi : mr;
        memcpy(o, m[c], LOW * sizeof(float));
        memset(o + LOW, 0, 192 * sizeof(float));
        for (int k = 0; k < 64; k++)
            for (int f = erb_range[k][0]; f < erb_range[k][1]; f++)
                o[LOW + f] += w_ierb[k * 192 + f] * m[c][LOW + k];
    }
}

/* ---- the outside --------------------------------------------------------------------- */

struct gtcrn *gtcrn_open(void)
{
    struct gtcrn *g = calloc(1, sizeof(*g));

    if (!g)
        return NULL;
    for (int i = 0; i < 512; i++) /* the root of a Hann window, for the sum of two */
        g->win[i] = (float)sin(M_PI * i / 512);
    for (int i = 0; i < 256; i++) {
        g->cs[i] = (float)cos(2 * M_PI * i / 512);
        g->sn[i] = (float)sin(2 * M_PI * i / 512);
    }
    return g;
}

void gtcrn_close(struct gtcrn *g)
{
    free(g);
}

void gtcrn_reset(struct gtcrn *g)
{
    memset(g->ov_in, 0, sizeof(g->ov_in));
    memset(g->ov_out, 0, sizeof(g->ov_out));
    memset(g->hist, 0, sizeof(g->hist));
    memset(g->pos, 0, sizeof(g->pos));
    memset(g->tra, 0, sizeof(g->tra));
    memset(g->inter, 0, sizeof(g->inter));
}

void gtcrn_run(struct gtcrn *g, const float *in, float *out, float floor)
{
    float re[512], im[512] = { 0 }, mr[NF], mi[NF];

    for (int i = 0; i < GTCRN_N; i++) {
        re[i] = g->ov_in[i] * g->win[i];
        re[GTCRN_N + i] = in[i] * g->win[GTCRN_N + i];
        g->ov_in[i] = in[i];
    }
    fft(g, re, im);
    net(g, re, im, mr, mi);
    for (int f = 0; f < NF; f++) {
        float a = mr[f], b = mi[f];
        if (floor > 0) {
            const float m = sqrtf(a * a + b * b);
            if (m < 1e-6f) {
                a = floor;
                b = 0;
            } else if (m < floor) {
                a *= floor / m;
                b *= floor / m;
            }
        }
        const float r = re[f] * a - im[f] * b, i = im[f] * a + re[f] * b;
        re[f] = r;
        im[f] = -i; /* conjugate: the forward FFT goes back then */
    }
    im[0] = im[256] = 0;
    for (int f = 1; f < 256; f++) {
        re[512 - f] = re[f];
        im[512 - f] = -im[f];
    }
    fft(g, re, im);
    for (int i = 0; i < GTCRN_N; i++) {
        out[i] = g->ov_out[i] + re[i] * g->win[i] / 512;
        g->ov_out[i] = re[GTCRN_N + i] * g->win[GTCRN_N + i] / 512;
    }
}
