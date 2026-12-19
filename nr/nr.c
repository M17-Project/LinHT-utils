/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nr.c: see nr.h */
#include "nr.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "../linht-m17/dsp.h"
#include "gtcrn.h"

#define FLOOR 0.063f /* -24 dB: what is always left, silence sounds like a fault */
#define TAPS 48      /* of the resamplers, each phase of the one up has 1 / L */
#define QUEUE 8192

struct nr {
    struct gtcrn *net;
    struct dsp_rs in, out;
    bool rs; /* not at 16 kHz */
    int lead;
    float b[GTCRN_N];
    int bn;
    float q[QUEUE]; /* samples that are ready */
    unsigned head, n;
};

struct nr *nr_open(int rate)
{
    struct nr *r = calloc(1, sizeof(*r));
    float h[TAPS * 3];

    if (!r)
        return NULL;
    r->net = gtcrn_open();
    r->rs = rate != 16000;
    r->lead = GTCRN_N * (rate / 1000) / 16 + 8;
    if (rate == 48000) {
        dsp_lowpass(h, 3 * TAPS, 7200.0f / 48000, 1);
        dsp_rs_init(&r->in, 1, 3, h, 3 * TAPS);
        dsp_lowpass(h, 3 * TAPS, 7200.0f / 48000, 3);
        dsp_rs_init(&r->out, 3, 1, h, 3 * TAPS);
    } else if (rate == 8000) {
        dsp_lowpass(h, 2 * TAPS, 3700.0f / 16000, 2);
        dsp_rs_init(&r->in, 2, 1, h, 2 * TAPS);
        dsp_lowpass(h, 2 * TAPS, 3700.0f / 16000, 1);
        dsp_rs_init(&r->out, 1, 2, h, 2 * TAPS);
    }
    if (!r->net || (r->rs && (!r->in.h || !r->out.h))) {
        nr_close(r);
        return NULL;
    }
    nr_reset(r);
    return r;
}

void nr_close(struct nr *r)
{
    if (!r)
        return;
    gtcrn_close(r->net);
    if (r->in.h)
        dsp_rs_free(&r->in);
    if (r->out.h)
        dsp_rs_free(&r->out);
    free(r);
}

void nr_reset(struct nr *r)
{
    gtcrn_reset(r->net);
    memset(r->b, 0, sizeof(r->b));
    memset(r->q, 0, sizeof(r->q));
    r->bn = 0;
    r->head = 0;
    r->n = (unsigned)r->lead; /* silence: as many samples come out as go in */
}

static void ready(struct nr *r, float v)
{
    if (r->n < QUEUE)
        r->q[(r->head + r->n++) % QUEUE] = v;
}

static void to_net(struct nr *r, float v)
{
    float o[4];

    r->b[r->bn++] = v;
    if (r->bn < GTCRN_N)
        return;
    r->bn = 0;
    gtcrn_run(r->net, r->b, r->b, FLOOR);
    for (int i = 0; i < GTCRN_N; i++) {
        if (!r->rs) {
            ready(r, r->b[i]);
            continue;
        }
        const int m = dsp_rs_push(&r->out, r->b[i], o);
        for (int j = 0; j < m; j++)
            ready(r, o[j]);
    }
}

void nr_run(struct nr *r, float *s, int n)
{
    for (int i = 0; i < n; i++) {
        float o[4];

        if (!r->rs) {
            to_net(r, s[i]);
        } else {
            const int m = dsp_rs_push(&r->in, s[i], o);
            for (int j = 0; j < m; j++)
                to_net(r, o[j]);
        }
        s[i] = 0;
        if (r->n) {
            s[i] = r->q[r->head];
            r->head = (r->head + 1) % QUEUE;
            r->n--;
        }
    }
}

void nr_run16(struct nr *r, int16_t *s, int n)
{
    for (int i = 0; i < n; i++) {
        float v = s[i] / 32768.0f;

        nr_run(r, &v, 1);
        v *= 32768;
        s[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
}
