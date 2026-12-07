/* SPDX-License-Identifier: GPL-3.0-or-later */
/* linht-m17: the M17 receiver, from 125 kS/s I/Q to frames */
#ifndef LINHT_M17_RX_H
#define LINHT_M17_RX_H

#include <stdbool.h>
#include <stdint.h>
#include <complex.h>
#include <m17.h>

#include "dsp.h"

#define RX_RATE 125000
#define RX_RING 4096 /* 48 kHz samples kept, more than a frame (1920) */

struct m17_rx_cb {
    /* a call starts or its LSF changes, or an SMS came (sms not NULL) */
    void (*fields)(void *user, const lsf_t *lsf, const char *sms);
    /* two Codec2 3200 frames, good false when they are to be muted */
    void (*voice)(void *user, const uint8_t c2[16], bool good);
    /* a call starts (lsf) or ends (NULL, frames received), may be NULL */
    void (*call)(void *user, const lsf_t *lsf, int frames);
};

struct m17_rx {
    struct m17_rx_cb cb;
    void *user;
    float vt; /* Viterbi threshold */

    /* DSP: 125 kHz -> 12.5 kHz -> discriminator -> 48 kHz with the RRC */
    struct dsp_cdec dec;
    struct dsp_rs rs;
    float complex dc_x, dc_y, prev;
    float complex cal_dc, cal_iq; /* CAL 2 and 5 for the frequency, 0 none */

    /* symbol sync, 10 samples per symbol */
    float x[RX_RING];
    long n;        /* samples so far */
    int state;
    long cand, peak_end, sync, payload_at, check_at;
    int ctype, ftype;
    float cand_r, g, d;
    int missed;
    bool decoded;

    /* frames */
    lsf_t lsf;        /* the call's */
    bool call;
    int frames;
    float max_e;
    lsf_t lich;       /* from the LICH */
    uint8_t lich_have;
    uint16_t next_fn;
    lsf_t pkt_lsf;
    bool pkt_ok;
    uint8_t pkt[33 * 25 + 1];
    int pkt_len;
};

int m17_rx_init(struct m17_rx *rx, const struct m17_rx_cb *cb, void *user);
void m17_rx_free(struct m17_rx *rx);
/* interleaved I/Q, full scale int32 */
void m17_rx_iq(struct m17_rx *rx, const int32_t *iq, unsigned frames);
/* lock lost or the stream stopped: end what is going on */
void m17_rx_reset(struct m17_rx *rx);

/* the log line format of gr-m17, gui_test reads "[M17_DEC] RX start",
 * "[M17_DEC] FN xxxx ... e=" and "[M17_DEC] RX end" */
void say(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
extern int verbose;

#endif
