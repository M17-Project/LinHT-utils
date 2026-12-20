/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rxafc.h: finds a RADE V2 signal and takes its frequency error out, in front
 * of librade.
 *
 * librade locks only within 31 Hz and smooths its own estimate over about
 * 20 s. At 434 MHz that is 0.07 ppm, and a transmitter that warms up moves by
 * up to 13 Hz in a second. So this one searches 500 Hz to both sides and
 * follows within half a second.
 *
 * The signal: 14 carriers at 1062.5 to 1875 Hz, 62.5 Hz apart, symbols of 160
 * samples at 8 kHz. The first 32 samples of a symbol are a copy of its last
 * 32. Their phase against each other is the frequency error, but only within
 * one carrier spacing. The whole carriers come from two things with the mean
 * shape they have over the carriers (measured with speech, the outer carriers
 * are weak): the power, and the correlation of each carrier with itself one
 * frame before. Noise averages out in the second one, and a wrong choice by
 * one carrier turns its sign. Wrong in less than 1 % of the starts at -3 dB
 * SNR, and checked again for two seconds after the lock.
 *
 * Following: the estimate for a moment uses the symbols before and after it,
 * so a steady drift leaves no error. The samples wait for that, 0.2 s.
 */
#ifndef LINHT_RXAFC_H
#define LINHT_RXAFC_H

#include <complex.h>
#include <math.h>
#include <stdbool.h>
#include <string.h>

#define AFC_FS 8000
#define AFC_M 128            /* a symbol without its prefix */
#define AFC_CP 32
#define AFC_SYM 160
#define AFC_STEP 62.5        /* Hz between two carriers */
#define AFC_C0 17            /* the first carrier, in steps */
#define AFC_NC 14
#define AFC_SPAN 8           /* search, carriers to both sides */
#define AFC_RING 16384       /* samples, 2 s */
#define AFC_TAPS 65
#define AFC_HALF 10          /* symbols before and after the estimate */
#define AFC_WIN (2 * AFC_HALF + 1)
#define AFC_BACK 30          /* symbols given to librade again after a lock */
#define AFC_LOOK 25          /* symbols the whole carriers are found with */
#define AFC_FOUND 2.0f       /* the least sum of both, noise stays below 1.5 */
#define AFC_CHECK 100        /* symbols after the lock in which they are checked */
#define AFC_OUT (AFC_SYM * (AFC_BACK + 2))

struct afc {
    float complex raw[AFC_RING]; /* as received */
    long n;                      /* samples so far */
    float complex wide[AFC_TAPS], narrow[AFC_TAPS];
    float complex hist[2 * AFC_TAPS];
    int hp;
    float complex y[3 * AFC_SYM]; /* filtered, the newest at the end */
    float complex r[AFC_SYM];     /* the correlation for every timing, smoothed */
    int good, bad;
    bool lock;
    int since, other, votes;     /* symbols since the lock, another choice of carriers */
    /* following */
    double ph;                   /* of the mixer in front of the narrow filter, turns */
    double f;                    /* the newest estimate, Hz: of the middle of the window */
    float complex w[AFC_WIN];
    float d[AFC_WIN];
    int wn;
    float coh;                   /* 0 noise ... 1 clean */
    /* to librade */
    double oph, of;              /* phase in turns, the frequency used last */
    long on;                     /* the next sample that goes out */
    float pw;
};

static inline void afc_filter(float complex *h, double f0, double half)
{
    double sum = 0;
    float a[AFC_TAPS];

    for (int i = 0; i < AFC_TAPS; i++) {
        const double t = i - (AFC_TAPS - 1) / 2.0, w = 0.54 - 0.46 * cos(2 * M_PI * i / (AFC_TAPS - 1));
        a[i] = (float)(w * (t == 0 ? 2 * half / AFC_FS : sin(2 * M_PI * half * t / AFC_FS) / (M_PI * t)));
        sum += a[i];
    }
    for (int i = 0; i < AFC_TAPS; i++)
        h[i] = (float)(a[i] / sum) * cexpf(I * (float)(2 * M_PI * f0 * (i - (AFC_TAPS - 1) / 2) / AFC_FS));
}

/* search again */
static inline void afc_reset(struct afc *a)
{
    memset(a->r, 0, sizeof(a->r));
    a->good = a->bad = 0;
    a->lock = false;
}

static inline void afc_init(struct afc *a)
{
    memset(a, 0, sizeof(*a));
    const double mid = AFC_STEP * (AFC_C0 + (AFC_NC - 1) / 2.0);
    afc_filter(a->wide, mid, 406 + AFC_SPAN * AFC_STEP);
    afc_filter(a->narrow, mid, 520);
}

static inline float complex afc_raw(const struct afc *a, long n)
{
    return n < 0 || n <= a->n - AFC_RING ? 0 : a->raw[n & (AFC_RING - 1)];
}

static inline double afc_wrap(double x, double m)
{
    return x - m * floor(x / m + 0.5);
}

/* the frequency error is frac Hz plus whole carriers: how many, -100: none */
static inline int afc_carriers(const struct afc *a, double frac, int timing, int look, float *score)
{
    enum { N = AFC_NC + 2 * AFC_SPAN };
    /* the mean shapes, the sum of the squares is 1 */
    static const float sp[AFC_NC] = { .0104f, .0230f, .0668f, .1441f, .2213f, .4009f, .4259f,
                                      .3111f, .2485f, .3925f, .3153f, .2234f, .1148f, .0292f },
                       sc[AFC_NC] = { .0064f, .0127f, .0476f, .1556f, .2127f, .4127f, .5048f,
                                      .2857f, .2222f, .4635f, .3080f, .2222f, .1175f, .0190f };
    static float complex turn[AFC_M];
    float p[N] = { 0 }, c[N] = { 0 }, all = 0, best = -1e9f, flat = 0;
    float complex two[2][N]; /* the last symbols of both kinds */
    int k0 = -100;
    /* the filter delays y by half its length */
    const long end = a->n - 2 * AFC_SYM + timing - (AFC_TAPS - 1) / 2;
    const float complex back = cexpf(-I * (float)(2 * M_PI * frac * 2 * AFC_SYM / AFC_FS));

    if (turn[0] == 0)
        for (int i = 0; i < AFC_M; i++)
            turn[i] = cexpf(-I * (float)(2 * M_PI * i / AFC_M));
    for (int s = look + 1; s >= 0; s--) {
        float complex x[AFC_M];
        const long at = end - (long)s * AFC_SYM - 8; /* inside the prefix */
        for (int i = 0; i < AFC_M; i++)
            x[i] = afc_raw(a, at + i) * cexpf(-I * (float)(2 * M_PI * frac * i / AFC_FS));
        for (int k = 0; k < N; k++) {
            const int b = AFC_C0 - AFC_SPAN + k;
            float complex t = 0;
            for (int i = 0; i < AFC_M; i++)
                t += x[i] * turn[b * i & (AFC_M - 1)];
            if (s < look) {
                p[k] += crealf(t) * crealf(t) + cimagf(t) * cimagf(t);
                c[k] += crealf(t * conjf(two[s & 1][k]) * back);
            }
            two[s & 1][k] = t;
        }
    }
    for (int k = 0; k < N; k++)
        all += p[k] / N;
    for (int i = 0; i < AFC_NC; i++)
        flat += sp[i];
    for (int k = -AFC_SPAN; k <= AFC_SPAN; k++) {
        float u = 0, v = 0;
        for (int i = 0; i < AFC_NC; i++) {
            u += p[k + AFC_SPAN + i] * sp[i];
            v += c[k + AFC_SPAN + i] * sc[i];
        }
        v = (2 * u + (k & 1 ? -v : v)) / (all + 1e-30f) - 2 * flat;
        if (v > best) {
            best = v;
            k0 = k;
        }
    }
    if (score)
        *score = best;
    return best > AFC_FOUND ? k0 : -100;
}

/* a symbol through the filter into y */
static inline void afc_run_filter(struct afc *a, const float complex *x, const float complex *h)
{
    memmove(a->y, a->y + AFC_SYM, 2 * AFC_SYM * sizeof(a->y[0]));
    for (int i = 0; i < AFC_SYM; i++) {
        float complex s = 0;
        a->hist[a->hp] = a->hist[a->hp + AFC_TAPS] = x[i];
        a->hp = (a->hp + 1) % AFC_TAPS;
        for (int k = 0; k < AFC_TAPS; k++)
            s += a->hist[a->hp + k] * h[AFC_TAPS - 1 - k];
        a->y[2 * AFC_SYM + i] = s;
    }
}

/* the prefixes of y against what they copy, for every timing: into r, returns the best one */
static inline int afc_correlate(struct afc *a, float keep, float complex *now, float *energy)
{
    float complex c = 0, v[AFC_SYM];
    float e = 0, d[AFC_SYM], m = 0;
    int g = 0;

#define AFC_P(i) (a->y[(i) + AFC_M] * conjf(a->y[i]))
#define AFC_E(i) (0.5f * (crealf(a->y[i]) * crealf(a->y[i]) + cimagf(a->y[i]) * cimagf(a->y[i]) + \
                  crealf(a->y[(i) + AFC_M]) * crealf(a->y[(i) + AFC_M]) + cimagf(a->y[(i) + AFC_M]) * cimagf(a->y[(i) + AFC_M])))
    for (int i = 0; i < AFC_CP; i++) {
        c += AFC_P(AFC_SYM - AFC_CP + i);
        e += AFC_E(AFC_SYM - AFC_CP + i);
    }
    for (int t = 0; t < AFC_SYM; t++) {
        v[t] = c;
        d[t] = e;
        a->r[t] = keep * a->r[t] + (1 - keep) * c / (e + 1e-20f);
        if (cabsf(a->r[t]) > m) {
            m = cabsf(a->r[t]);
            g = t;
        }
        if (t < AFC_SYM - 1) {
            c += AFC_P(AFC_SYM + t) - AFC_P(AFC_SYM - AFC_CP + t);
            e += AFC_E(AFC_SYM + t) - AFC_E(AFC_SYM - AFC_CP + t);
        }
    }
#undef AFC_P
#undef AFC_E
    *now = v[g];
    *energy = d[g];
    return g;
}

/* samples up to 'to' for librade, the frequency goes to f in a straight line */
static inline int afc_give(struct afc *a, long to, double f, float complex *out)
{
    const int n = (int)(to - a->on);
    const double df = n > 0 ? (f - a->of) / n : 0;

    for (int i = 0; i < n; i++) {
        const float complex x = afc_raw(a, a->on++);
        a->of += df;
        a->oph += a->of / AFC_FS;
        a->oph -= floor(a->oph);
        a->pw += 0.0012f * (crealf(x) * crealf(x) + cimagf(x) * cimagf(x) - a->pw);
        out[i] = x * cexpf(-I * (float)(2 * M_PI * a->oph)) * (0.7f / sqrtf(a->pw + 1e-20f));
    }
    return n > 0 ? n : 0;
}

/* from now on this frequency, the window is filled from the past */
static inline void afc_lock(struct afc *a, double f)
{
    float complex now;
    float e;

    a->lock = true;
    a->bad = 0;
    a->f = a->of = f;
    a->wn = 0;
    a->on = a->n - AFC_BACK * AFC_SYM;
    a->ph = 0;
    a->pw = 0;
    for (int i = 0; i < 800; i++)
        a->pw += cabsf(afc_raw(a, a->n - 1 - i)) * cabsf(afc_raw(a, a->n - 1 - i)) / 800;
    memset(a->r, 0, sizeof(a->r));
    for (int s = AFC_WIN + 6; s > 0; s--) {
        float complex old[AFC_SYM];
        for (int i = 0; i < AFC_SYM; i++) {
            old[i] = afc_raw(a, a->n - (long)s * AFC_SYM + i) * cexpf(-I * (float)(2 * M_PI * a->ph));
            a->ph += a->f / AFC_FS;
            a->ph -= floor(a->ph);
        }
        afc_run_filter(a, old, a->narrow);
        afc_correlate(a, 0.93f, &now, &e);
        a->w[a->wn % AFC_WIN] = now * cexpf(I * (float)(2 * M_PI * a->f * AFC_M / AFC_FS));
        a->d[a->wn++ % AFC_WIN] = e;
    }
}

/*
 * 160 samples in, returns how many are in out (AFC_OUT at most) for librade,
 * 0: no signal. The first after a lock are the last half second.
 */
static inline int afc_push(struct afc *a, const float complex *x, float complex *out)
{
    float complex now, sum = 0, z[AFC_SYM];
    float e, es = 0;

    for (int i = 0; i < AFC_SYM; i++)
        a->raw[(a->n + i) & (AFC_RING - 1)] = x[i];
    a->n += AFC_SYM;
    if (!a->lock) {
        afc_run_filter(a, x, a->wide);
        const int g = afc_correlate(a, 0.93f, &now, &e);
        float hi = cabsf(a->r[g]), lo = 1;
        for (int t = 0; t < AFC_SYM; t++)
            lo = fminf(lo, cabsf(a->r[t]));
        /* the same at every timing is a carrier, not RADE */
        a->good = hi > 0.17f && hi > 2.5f * lo ? a->good + 1 : 0;
        if (a->good < 12 || a->good % 4)
            return 0;
        const double frac = cargf(a->r[g]) * AFC_FS / (2 * M_PI * AFC_M);
        const int k = afc_carriers(a, frac, g, AFC_LOOK, NULL);
        if (k == -100)
            return 0;
        afc_lock(a, frac + k * AFC_STEP);
        a->since = a->votes = 0;
    } else {
        const double f = a->f;
        for (int i = 0; i < AFC_SYM; i++) {
            z[i] = x[i] * cexpf(-I * (float)(2 * M_PI * a->ph));
            a->ph += f / AFC_FS;
            a->ph -= floor(a->ph);
        }
        afc_run_filter(a, z, a->narrow);
        const int g = afc_correlate(a, 0.93f, &now, &e);
        if (++a->since <= AFC_CHECK && a->since % 10 == 0) {
            const int k = afc_carriers(a, f, g, 2 * AFC_LOOK, NULL);
            a->votes = k != 0 && k != -100 ? (k == a->other ? a->votes + 1 : 1) : 0;
            a->other = k;
            if (a->votes == 2) { /* the wrong ones: again, with the last half second */
                afc_lock(a, f + k * AFC_STEP);
                a->votes = 0;
                return 0;
            }
        }
        /* as it would be without the mixer, so the mixer may move */
        a->w[a->wn % AFC_WIN] = now * cexpf(I * (float)(2 * M_PI * f * AFC_M / AFC_FS));
        a->d[a->wn++ % AFC_WIN] = e;
    }
    for (int i = 0; i < AFC_WIN; i++) {
        sum += a->w[i];
        es += a->d[i];
    }
    a->coh = cabsf(sum) / (es + 1e-20f);
    if (a->coh > 0.15f) {
        a->f += afc_wrap(cargf(sum) * AFC_FS / (2 * M_PI * AFC_M) - a->f, AFC_STEP);
        a->bad = 0;
    } else if (++a->bad > 75) { /* 1.5 s */
        afc_reset(a);
        return 0;
    }
    /* the estimate is for the middle of the window, so are the samples */
    return afc_give(a, a->n - AFC_HALF * AFC_SYM - AFC_SYM - (AFC_TAPS - 1) / 2, a->f, out);
}

#endif
