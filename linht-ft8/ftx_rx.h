/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * FT8 and FT4 reception with kgoba's ft8_lib (MIT): audio at 12.5 kS/s
 * with its UTC time in, the slots (15 s, 7.5 s) taken from the time, the
 * waterfall of each slot, and near its end a snapshot that ftx_decode()
 * decodes, in another thread if the caller wants (it takes up to a few
 * hundred ms on an A55). No hardware here.
 */
#ifndef FTX_RX_H
#define FTX_RX_H

#include <stdbool.h>
#include <stdint.h>

#include <common/monitor.h>
#include <ft8/decode.h>
#include <ft8/message.h>

#define FTX_FS 12500

struct ftx_msg {
    double slot;  /* UTC of the slot start, s since 1970 */
    float snr;    /* dB, an estimate from the sync score */
    float dt;     /* s, against the slot start + 0.5 s (FT8) */
    float freq;   /* audio Hz */
    char text[FTX_MAX_MESSAGE_LENGTH];
};

struct ftx_snap {
    ftx_waterfall_t wf; /* its own copy of the magnitudes */
    double slot;
    int min_bin;
    float symbol_period;
};

struct ftx_rx {
    ftx_protocol_t proto;
    monitor_t mon;
    float slot_s, decode_at; /* slot length, and when in it the snapshot is made */
    double slot;             /* UTC of the current slot, -1 none */
    bool taken;              /* this slot's snapshot is made */
    float *block;            /* audio of one analysis step */
    int fill;
};

bool ftx_rx_init(struct ftx_rx *r, ftx_protocol_t proto);
void ftx_rx_free(struct ftx_rx *r);

/* n audio samples, the first at UTC t. A slot ends: true, *snap holds its
 * waterfall (free it with ftx_snap_free) */
bool ftx_rx_push(struct ftx_rx *r, const float *audio, int n, double t, struct ftx_snap *snap);

/* the messages of a snapshot, at most max: their number */
int ftx_decode(const struct ftx_snap *s, struct ftx_msg *out, int max);
void ftx_snap_free(struct ftx_snap *s);

#endif
