/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * WSPR reception: the complex 12.5 kS/s of usb.h (audio f at f - 1600 Hz)
 * with its UTC time in, the WSPR band (audio 1400 to 1600 Hz) at 375 S/s
 * for each 2-minute slot (from even minutes), near its end a snapshot that
 * wspr_decode_snap() decodes with WSJT-X's wsprd (in Guenael Jouchet's
 * library form, rtlsdr-wsprd, GPL-3.0). Decoding takes seconds: another
 * thread, one at a time (wsprd keeps global state). No hardware here.
 */
#ifndef WSPR_RX_H
#define WSPR_RX_H

#include <complex.h>
#include <stdbool.h>

#include "ftx_rx.h" /* struct ftx_msg */
#include "usb.h"

#define WSPR_FS 375
#define WSPR_SLOT 120
#define WSPR_N (WSPR_SLOT * WSPR_FS)

struct wspr_snap {
    double slot;
    float *i, *q; /* WSPR_N samples each */
};

struct wspr_rx {
    struct fir_dec a, b;           /* 12.5 kS/s -> 1250 S/s, then 160 Hz */
    double complex osc, step;      /* the WSPR centre to 0 Hz */
    long renorm;
    double slot;                   /* UTC of the current slot, -1 none */
    bool taken;
    float i[WSPR_N], q[WSPR_N];
    float complex prev;            /* the last 1250 S/s sample and its time */
    double prev_t;
    bool have_prev;
    long phase;                    /* input samples to the next 1250 S/s one */
};

bool wspr_rx_init(struct wspr_rx *w);
void wspr_rx_free(struct wspr_rx *w);

/* n samples of usb_push()'s iq, the first at UTC t. A slot ends: true,
 * *snap holds it (free with wspr_snap_free) */
bool wspr_rx_push(struct wspr_rx *w, const float complex *iq, int n, double t, struct wspr_snap *snap);

/* the messages of a snapshot, at most max: their number; dial: Hz */
int wspr_decode_snap(const struct wspr_snap *s, unsigned dial, struct ftx_msg *out, int max);
void wspr_snap_free(struct wspr_snap *s);

#endif
