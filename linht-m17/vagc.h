/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vagc.h: the level of received speech, 8 kHz, in blocks of 20 ms.
 *
 * Stations differ by 20 dB and more in loudness. A control on the peaks (the
 * maximum of the last half second to full scale, as in DSD and what came
 * from it) turns down for one click and turns the noise up in a pause. This
 * one follows the loudness of the speech alone: the RMS of the blocks with
 * speech in them, not the pauses. It goes to VAGC_TARGET, fast at the start
 * of a call and slowly after that. The peaks have a limiter of their own,
 * for the block they are in.
 *
 * The loudness of the last VAGC_TALKERS stations is kept, so that one who
 * was heard before starts at the right level.
 */
#ifndef LINHT_VAGC_H
#define LINHT_VAGC_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define VAGC_N 160            /* a block, 20 ms */
#define VAGC_TARGET -17.0f    /* dBFS RMS of the speech */
#define VAGC_MAX 30.0f        /* most gain, dB, and most attenuation */
#define VAGC_MIN -12.0f
#define VAGC_START -30.0f     /* the loudness of a station not heard yet, dBFS */
#define VAGC_FLOOR -55.0f     /* below it is never speech */
#define VAGC_BELOW 14.0f      /* nor this much below the loudness */
#define VAGC_PEAK 0.89f       /* limiter, of full scale: -1 dBFS */
#define VAGC_TALKERS 32

struct vagc {
    float loud;               /* of the speech now, dBFS */
    float gain;               /* linear, at the end of the last block */
    unsigned speech;          /* blocks with speech in this call */
    unsigned quiet;           /* blocks in a row below the speech level */
    char who[12];
    struct {
        char who[12];
        float loud;
        unsigned used;
    } t[VAGC_TALKERS];
    unsigned clock;
};

static inline void vagc_init(struct vagc *a)
{
    memset(a, 0, sizeof(*a));
    a->loud = VAGC_START;
    a->gain = powf(10, (VAGC_TARGET - VAGC_START) / 20);
}

/* keep what is known about the station of this call */
static inline void vagc_keep(struct vagc *a)
{
    int o = 0;

    if (!a->who[0] || a->speech < 25) /* half a second of speech at least */
        return;
    for (int i = 0; i < VAGC_TALKERS; i++) {
        if (!strcmp(a->t[i].who, a->who)) {
            o = i;
            break;
        }
        if (a->t[i].used < a->t[o].used)
            o = i;
    }
    snprintf(a->t[o].who, sizeof(a->t[o].who), "%s", a->who);
    a->t[o].loud = a->loud;
    a->t[o].used = ++a->clock;
}

/* another station talks, "" unknown */
static inline void vagc_talker(struct vagc *a, const char *who)
{
    if (!strcmp(a->who, who))
        return;
    vagc_keep(a);
    snprintf(a->who, sizeof(a->who), "%s", who);
    a->speech = a->quiet = 0;
    a->loud = VAGC_START;
    for (int i = 0; i < VAGC_TALKERS; i++)
        if (who[0] && !strcmp(a->t[i].who, who)) {
            a->loud = a->t[i].loud;
            a->speech = 50; /* known: no fast start */
            a->t[i].used = ++a->clock;
        }
}

static inline void vagc_run(struct vagc *a, int16_t s[VAGC_N])
{
    float e = 0, peak = 1, l, g, step, d;

    for (int i = 0; i < VAGC_N; i++) {
        float v = s[i], m = fabsf(v);
        e += v * v;
        if (m > peak)
            peak = m;
    }
    l = 10 * log10f(e / VAGC_N / (32768.0f * 32768.0f) + 1e-12f);
    if (l > VAGC_FLOOR && l > a->loud - VAGC_BELOW) {
        /* louder counts more than softer: the loudness is that of the
         * vowels. The first half second of a station is learnt fast. */
        bool first = a->speech < 25;
        a->loud += (l > a->loud ? (first ? 0.35f : 0.10f) : (first ? 0.08f : 0.012f)) * (l - a->loud);
        a->speech++;
        a->quiet = 0;
    } else if (l > VAGC_FLOOR && ++a->quiet > 50) {
        a->loud -= 0.2f; /* 1 s of softer speech: 10 dB/s down to it */
    }
    g = VAGC_TARGET - a->loud;
    g = powf(10, (g > VAGC_MAX ? VAGC_MAX : g < VAGC_MIN ? VAGC_MIN : g) / 20);
    if (g * peak > VAGC_PEAK * 32767)
        g = VAGC_PEAK * 32767 / peak;
    /* down within 2.5 ms, for the limiter, up over the block */
    step = g < a->gain ? 20 : VAGC_N;
    d = (g - a->gain) / step;
    for (int i = 0; i < VAGC_N; i++) {
        float v;
        if (i < (int)step)
            a->gain += d;
        v = s[i] * a->gain;
        s[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    a->gain = g;
}

#endif
