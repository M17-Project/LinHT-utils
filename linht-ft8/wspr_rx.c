/* SPDX-License-Identifier: GPL-3.0-or-later */
/* WSPR reception, see wspr_rx.h */
#include "wspr_rx.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <wsprd.h>

#define LATE_START 0.5   /* a slot joined later is not decoded (WSPR starts at +1 s) */
#define SNAP_AT 116.0    /* the transmission ends at 111.6 s, a little drift on top */

bool wspr_rx_init(struct wspr_rx *w)
{
    memset(w, 0, sizeof(*w));
    /* the WSPR centre (audio 1500 Hz) is at -100 Hz in usb.h's iq */
    w->osc = 1;
    w->step = cexp(I * 2 * M_PI * (USB_MID_HZ - 1500.0) / USB_FS_OUT);
    w->slot = -1;
    w->taken = true;
    if (!usb_fir_init(&w->a, USB_FS_OUT, 300, 950, 10) || !usb_fir_init(&w->b, USB_FS_OUT / 10.0, 160, 215, 1)) {
        wspr_rx_free(w);
        return false;
    }
    return true;
}

void wspr_rx_free(struct wspr_rx *w)
{
    usb_fir_free(&w->a);
    usb_fir_free(&w->b);
}

static void snapshot(const struct wspr_rx *w, struct wspr_snap *s)
{
    s->slot = w->slot;
    s->i = malloc(sizeof(float) * WSPR_N);
    s->q = malloc(sizeof(float) * WSPR_N);
    if (s->i && s->q) {
        memcpy(s->i, w->i, sizeof(w->i));
        memcpy(s->q, w->q, sizeof(w->q));
    }
}

bool wspr_rx_push(struct wspr_rx *w, const float complex *iq, int n, double t, struct wspr_snap *snap)
{
    /* the two filters delay by half their length */
    const double delay = (w->a.ntap - 1) / 2.0 / USB_FS_OUT + (w->b.ntap - 1) / 2.0 / (USB_FS_OUT / 10.0);
    bool made = false;

    for (int k = 0; k < n; k++) {
        float complex y, z;
        w->osc *= w->step;
        if (!usb_fir_push(&w->a, iq[k] * (float complex)w->osc, &y) || !usb_fir_push(&w->b, y, &z))
            continue;
        double tb = t + (double)k / USB_FS_OUT - delay, slot = floor(tb / WSPR_SLOT) * WSPR_SLOT;
        if (slot != w->slot) { /* a new slot: from its start, else not at all */
            w->slot = slot;
            w->taken = tb - slot > LATE_START;
            memset(w->i, 0, sizeof(w->i));
            memset(w->q, 0, sizeof(w->q));
            w->have_prev = false;
        }
        if (w->taken)
            continue;
        if (w->have_prev) { /* the 375 S/s samples between the last and this one */
            long k0 = (long)ceil((w->prev_t - slot) * WSPR_FS), k1 = (long)floor((tb - slot) * WSPR_FS);
            for (long j = k0 < 0 ? 0 : k0; j <= k1 && j < WSPR_N; j++) {
                double tj = slot + (double)j / WSPR_FS, a = (tj - w->prev_t) / (tb - w->prev_t);
                float complex v = w->prev + (float)a * (z - w->prev);
                w->i[j] = crealf(v);
                w->q[j] = cimagf(v);
            }
        }
        w->prev = z;
        w->prev_t = tb;
        w->have_prev = true;
        if (tb - slot >= SNAP_AT && !made) {
            snapshot(w, snap);
            w->taken = made = true;
        }
    }
    if ((w->renorm += n) > 100000) {
        w->osc /= cabs(w->osc);
        w->renorm = 0;
    }
    return made;
}

int wspr_decode_snap(const struct wspr_snap *s, unsigned dial, struct ftx_msg *out, int max)
{
    static struct decoder_results res[50];
    struct decoder_options o;
    float peak = 1e-24f;
    int nres = 0, n = 0;

    if (!s->i || !s->q)
        return 0;
    /* wsprd wants the samples at about half of full scale, as rtlsdr-wsprd does */
    for (int k = 0; k < WSPR_N; k++) {
        if (fabsf(s->i[k]) > peak)
            peak = fabsf(s->i[k]);
        if (fabsf(s->q[k]) > peak)
            peak = fabsf(s->q[k]);
    }
    for (int k = 0; k < WSPR_N; k++) {
        s->i[k] *= 0.5f / peak;
        s->q[k] *= 0.5f / peak;
    }
    memset(&o, 0, sizeof(o));
    o.freq = (int)dial;
    o.npasses = 2;     /* the options of rtlsdr-wsprd */
    o.subtraction = 1;
    wspr_decode(s->i, s->q, WSPR_N, o, res, &nres);
    for (int k = 0; k < nres && n < max; k++) {
        struct ftx_msg *m = &out[n++];
        m->slot = s->slot;
        m->snr = res[k].snr;
        m->dt = res[k].dt + 1.0f; /* wsprd counts from 1 s before the nominal start */
        m->freq = (float)(res[k].freq * 1e6 - dial); /* wsprd: dial + (1500 + offset) in MHz */
        snprintf(m->text, sizeof(m->text), "%s", res[k].message);
    }
    return n;
}

void wspr_snap_free(struct wspr_snap *s)
{
    free(s->i);
    free(s->q);
    s->i = s->q = NULL;
}
