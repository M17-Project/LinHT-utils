/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * pi/4-DQPSK demodulator, tetra_demod of libtetra as a streaming function:
 * RRC matched filter at arbitrary time instants, Gardner timing recovery,
 * differential detection with residual-rotation tracking. Bursts (DMO) start
 * after gaps in which the loops drift: a jump in power marks a burst start.
 */
#include "dem.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define SYMRATE 18000.0
#define RRC_ALPHA 0.35
#define RRC_SPAN 8  /* symbols on each side */
#define RRC_RES 256 /* table points per symbol */

#define ACQ_LEAD 8    /* symbols of look-ahead for burst starts */
#define ACQ_LEN 48    /* symbols used to acquire a burst */
#define ACQ_PHASES 16 /* timing phases tried per symbol */
#define ACQ_JUMP 5.0  /* power rise marking a burst start (7 dB) */
#define ROT_MAX 0.7   /* carrier offset followed, rad per symbol (2 kHz) */
#define ACQ_HOLD 128  /* symbols before another burst start */

static float rrc_tab[2 * RRC_SPAN * RRC_RES + 1];

static double rrc(double t)
{
    const double a = RRC_ALPHA;
    double x;

    if (fabs(t) < 1e-9)
        return 1.0 - a + 4.0 * a / M_PI;
    if (fabs(fabs(t) - 1.0 / (4.0 * a)) < 1e-9) {
        x = (1.0 + 2.0 / M_PI) * sin(M_PI / (4.0 * a)) +
            (1.0 - 2.0 / M_PI) * cos(M_PI / (4.0 * a));
        return a / sqrt(2.0) * x;
    }
    x = sin(M_PI * t * (1.0 - a)) + 4.0 * a * t * cos(M_PI * t * (1.0 + a));
    return x / (M_PI * t * (1.0 - 16.0 * a * a * t * t));
}

static void rrc_init(void)
{
    for (int i = 0; i <= 2 * RRC_SPAN * RRC_RES; i++)
        rrc_tab[i] = rrc((double)(i - RRC_SPAN * RRC_RES) / RRC_RES);
}

struct dem {
    double fs;
    double sps; /* input samples per symbol */
    float complex *buf; /* mixed input samples */
    size_t buf_len, buf_cap;
    long buf_base; /* absolute index of buf[0] */

    double t_next; /* absolute sample time of next symbol */
    float complex prev_sym;
    double rot; /* residual rotation per symbol (rad) */
    double pwr_fast, pwr_slow, pwr_peak;
    double ahead_fast, ahead_slow; /* power ACQ_LEAD symbols ahead */
    long acq_hold;
    int force;
    long nacq;
    double gain_ted, gain_rot;
    int have_prev;
    dem_cb cb;
    void *user;
    int8_t soft[64];
    unsigned nsoft;
    long nsym;
};

static float complex mf_at(struct dem *d, double t)
{
    long lo = (long)ceil(t - RRC_SPAN * d->sps);
    long hi = (long)floor(t + RRC_SPAN * d->sps);
    float complex acc = 0;

    for (long n = lo; n <= hi; n++) {
        long i = n - d->buf_base;
        double u = (t - n) / d->sps;
        long k;

        if (i < 0 || i >= (long)d->buf_len)
            continue;
        k = lround((u + RRC_SPAN) * RRC_RES);
        if (k < 0 || k > 2 * RRC_SPAN * RRC_RES)
            continue;
        acc += d->buf[i] * rrc_tab[k];
    }
    return acc;
}

static void emit(struct dem *d, float complex w)
{
    float m = cabsf(w) + 1e-12f;
    float sb1 = -cimagf(w) / m; /* B(2k-1) = 1 when Im < 0 */
    float sb2 = -crealf(w) / m; /* B(2k)   = 1 when Re < 0 */

    d->soft[d->nsoft++] =
        (int8_t)lrintf(fmaxf(-127.f, fminf(127.f, sb1 * 127.f)));
    d->soft[d->nsoft++] =
        (int8_t)lrintf(fmaxf(-127.f, fminf(127.f, sb2 * 127.f)));
    if (d->nsoft == sizeof(d->soft)) {
        d->cb(d->user, d->soft, d->nsoft);
        d->nsoft = 0;
    }
    d->nsym++;
}

/*
 * Burst start: timing phase and rotation from the 4th power of the
 * differential symbols over the first ACQ_LEN symbols.
 */
static void acquire(struct dem *d)
{
    double t0 = d->t_next + (ACQ_LEAD - 3) * d->sps;
    double best = -1, best_ph = 0, best_pwr = 0;
    float complex best_sum = 0;

    for (int i = 0; i < ACQ_PHASES; i++) {
        double ph = (i - ACQ_PHASES / 2) * d->sps / ACQ_PHASES;
        float complex prev = mf_at(d, t0 + ph), sum = 0;
        double pwr = 0;

        for (int k = 1; k <= ACQ_LEN; k++) {
            float complex y = mf_at(d, t0 + ph + k * d->sps);
            float complex z = y * conjf(prev);
            float m = cabsf(z) + 1e-12f;

            z /= m;
            sum += z * z * z * z;
            pwr += crealf(y * conjf(y));
            prev = y;
        }
        if (cabsf(sum) > best) {
            best = cabsf(sum);
            best_ph = ph;
            best_sum = sum;
            best_pwr = pwr / ACQ_LEN;
        }
    }
    d->t_next += best_ph;
    d->rot = cargf(-best_sum) / 4.0;
    /* The timing error is normalised by pwr_slow: start from the burst's
     * level, not from the noise before it. */
    d->pwr_fast = d->pwr_slow = best_pwr;
    if (best_pwr > d->pwr_peak)
        d->pwr_peak = best_pwr;
    d->acq_hold = ACQ_HOLD;
    d->nacq++;
}

/* Produce all symbols whose filter support is inside the buffer. */
static void run(struct dem *d)
{
    double margin = RRC_SPAN * d->sps + 2;
    double look = (ACQ_LEAD + ACQ_LEN + 2) * d->sps + margin;
    double end = (double)(d->buf_base + (long)d->buf_len);

    while (d->t_next + look < end) {
        float complex ya = mf_at(d, d->t_next + ACQ_LEAD * d->sps);
        double pa = crealf(ya * conjf(ya));

        if (d->nsym == 0 && d->ahead_slow == 0)
            d->ahead_slow = d->ahead_fast = pa;
        d->ahead_fast = 0.875 * d->ahead_fast + 0.125 * pa;
        if (d->acq_hold > 0)
            d->acq_hold--;
        else if (d->force || d->ahead_fast > ACQ_JUMP * d->ahead_slow) {
            acquire(d);
            d->force = 0;
        }
        d->ahead_slow = (1 - 1.0 / 256) * d->ahead_slow + pa / 256;

        float complex y = mf_at(d, d->t_next);
        float complex ym = mf_at(d, d->t_next - d->sps / 2);
        double p = crealf(y * conjf(y));
        int active;

        d->pwr_fast = 0.9 * d->pwr_fast + 0.1 * p;
        d->pwr_slow = 0.999 * d->pwr_slow + 0.001 * p;
        if (d->pwr_slow > d->pwr_peak)
            d->pwr_peak = d->pwr_slow;
        else
            d->pwr_peak *= 0.99999;
        /* Freeze loops in the gaps between bursts. */
        active = d->pwr_fast > 0.05 * d->pwr_peak;

        if (d->have_prev) {
            float complex z = y * conjf(d->prev_sym);
            float complex w = z * cexpf(-I * (float)d->rot);

            if (active) {
                float complex w4 = w * w * w * w;
                double e = cargf(-w4) / 4.0;
                double ted = crealf((y - d->prev_sym) * conjf(ym)) /
                             (d->pwr_slow + 1e-9);

                d->rot += d->gain_rot * e;
                if (fabs(d->rot) > ROT_MAX) /* noise, or too far off */
                    d->rot = 0;
                d->t_next -= d->gain_ted * ted * d->sps;
            }
            emit(d, w);
        }
        d->prev_sym = y;
        d->have_prev = 1;
        d->t_next += d->sps;
    }

    /* Drop samples no longer needed. */
    long keep_from = (long)floor(d->t_next - margin) - 1 - d->buf_base;

    if (keep_from > 0 && keep_from < (long)d->buf_len) {
        memmove(d->buf, d->buf + keep_from,
                (d->buf_len - keep_from) * sizeof(*d->buf));
        d->buf_len -= keep_from;
        d->buf_base += keep_from;
    }
}

struct dem *dem_new(double fs, dem_cb cb, void *user)
{
    struct dem *d = calloc(1, sizeof(*d));

    if (!d)
        return NULL;
    rrc_init();
    d->fs = fs;
    d->sps = fs / SYMRATE;
    d->t_next = RRC_SPAN * d->sps + 1;
    d->gain_ted = 0.02;
    d->gain_rot = 0.01;
    d->cb = cb;
    d->user = user;
    return d;
}

void dem_free(struct dem *d)
{
    if (d)
        free(d->buf);
    free(d);
}

void dem_reacquire(struct dem *d)
{
    d->force = 1;
}

double dem_offset_hz(const struct dem *d)
{
    return d->rot / (2 * M_PI) * SYMRATE;
}

void dem_push(struct dem *d, const float complex *x, unsigned n)
{
    if (d->buf_len + n > d->buf_cap) {
        size_t cap = 2 * (d->buf_len + n);
        float complex *p = realloc(d->buf, cap * sizeof(*p));

        if (!p)
            return;
        d->buf = p;
        d->buf_cap = cap;
    }
    memcpy(d->buf + d->buf_len, x, n * sizeof(*x));
    d->buf_len += n;
    run(d);
}
