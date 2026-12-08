/* SPDX-License-Identifier: GPL-3.0-or-later */
/* linht-m17: the M17 transmitter, from frames to 125 kS/s I/Q */
#ifndef LINHT_M17_TX_H
#define LINHT_M17_TX_H

#include <stdbool.h>
#include <stdint.h>
#include <complex.h>
#include <m17.h>

#include "dsp.h"

#define TX_RATE 125000
/* I/Q frames for n symbols, at most (125000 / 4800 = 26.04 per symbol) */
#define TX_IQ_MAX(n) ((n) * 27 + 1)
#define META_BLOCKS 4

struct m17_tx {
    struct dsp_rs rs; /* 4800 -> 125000 Hz, the RRC pulse shaping */
    double ph;
    float complex dc;
    float complex iq; /* the IQ correction of Setup > Calibration, 0 none */
    float scale;      /* the carrier's amplitude against 0.5 (the power level) */

    lsf_t lsf;  /* as sent now, the LICH comes from it */
    uint8_t meta[META_BLOCKS][14];
    int meta_n, meta_idx;
    bool meta_new; /* a new META waits for the next superframe */
    uint8_t meta_next[14];
    uint16_t fn;
    uint8_t lich_cnt;
};

int m17_tx_init(struct m17_tx *tx, float complex dc);

/* a voice stream: lsf without META, meta[n] the META blocks (a Text Data
 * message has up to 4, they take turns at each superframe). Writes the
 * preamble and the LSF, returns the symbols written (384). */
int m17_tx_stream(struct m17_tx *tx, const lsf_t *lsf, const uint8_t meta[][14], int n,
                  float *sym);
/* a new single META (GNSS) from the next superframe on */
void m17_tx_meta(struct m17_tx *tx, const uint8_t meta[14]);
/* one stream frame, then the EOT frame when last: 192 or 384 symbols */
int m17_tx_frame(struct m17_tx *tx, const uint8_t c2[16], bool last, float *sym);
/* a whole SMS transmission: preamble, LSF, packet frames, EOT */
int m17_tx_sms(struct m17_tx *tx, const lsf_t *lsf, const char *text, float *sym);
#define TX_SMS_SYMBOLS ((3 + 33) * SYM_PER_FRA)

/* symbols to I/Q (int32 interleaved), returns the I/Q frames written */
int m17_tx_iq(struct m17_tx *tx, const float *sym, int n, int32_t *iq);
/* the unmodulated carrier, for padding */
void m17_tx_rest(const struct m17_tx *tx, int32_t iq[2]);

#endif
