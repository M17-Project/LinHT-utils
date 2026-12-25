/* SPDX-License-Identifier: GPL-3.0-or-later */
/* linht-m17: the M17 transmitter, from frames to 125 kS/s I/Q */
#ifndef LINHT_M17_TX_H
#define LINHT_M17_TX_H

#include <stdbool.h>
#include <stdint.h>
#include <complex.h>
#include <m17.h>

#include "dsp.h"
#include "m17crypt.h"
#include "m17sig.h"

#define TX_RATE 125000
/* I/Q frames for n symbols, at most (125000 / 4800 = 26.04 per symbol) */
#define TX_IQ_MAX(n) ((n) * 27 + 1)
#define META_BLOCKS 4
/* m17_tx_frame() at most: the last voice frame, the Authentication Frame,
 * the 4 signature frames and the EOT */
#define TX_FRAME_SYMBOLS (7 * SYM_PER_FRA)
/* a signed stream ends before its FN reaches the Authentication Frame's */
#define TX_SIGN_FN_LAST 0x7FFA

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

    /* signing (M17 spec 2.2.0, Digital Signatures): the stream hash runs
     * from FN 0 when the LSF has the Signed Stream bit */
    bool key_ok;
    uint8_t key[32];    /* the private key */
    uint8_t signer[6];  /* the Signer Callsign of the Authentication Frame */
    bool sign;          /* this stream */
    m17sig_ctx_t sig;   /* holds pointers into itself: struct m17_tx stays put */

    /* encryption (M17 spec, Encryption Types): the payload of the voice
     * frames, AES with the nonce in META. m17_tx_crypt() before the stream */
    struct m17_crypt enc;
};

int m17_tx_init(struct m17_tx *tx, float complex dc);

/* a voice stream: lsf without META, meta[n] the META blocks (a Text Data
 * message has up to 4, they take turns at each superframe). Writes the
 * preamble and the LSF, returns the symbols written (384). */
int m17_tx_stream(struct m17_tx *tx, const lsf_t *lsf, const uint8_t meta[][14], int n,
                  float *sym);
/* the private key and the callsign of its owner for signed streams, key
 * NULL: none (an LSF with the Signed Stream bit then goes out unsigned).
 * Returns -1 when the callsign cannot be encoded. */
int m17_tx_key(struct m17_tx *tx, const uint8_t key[32], const char *signer);
/* the key of the next streams, NULL: in clear. The caller puts the TYPE
 * bits (m17_crypt_type()) and, AES, the nonce as the META into the LSF */
void m17_tx_crypt(struct m17_tx *tx, const struct m17_key *k);
/* the stream must end with the next frame (signed: the FN limit) */
bool m17_tx_full(const struct m17_tx *tx);
/* a new single META (GNSS) from the next superframe on */
void m17_tx_meta(struct m17_tx *tx, const uint8_t meta[14]);
/* one stream frame, then the EOT frame when last: 192 or 384 symbols, a
 * signed stream ends with the Authentication Frame and the 4 signature
 * frames before the EOT (TX_FRAME_SYMBOLS) */
int m17_tx_frame(struct m17_tx *tx, const uint8_t c2[16], bool last, float *sym);
/* a whole SMS transmission: preamble, LSF, packet frames, EOT */
int m17_tx_sms(struct m17_tx *tx, const lsf_t *lsf, const char *text, float *sym);
#define TX_SMS_SYMBOLS ((3 + 33) * SYM_PER_FRA)

/* symbols to I/Q (int32 interleaved), returns the I/Q frames written */
int m17_tx_iq(struct m17_tx *tx, const float *sym, int n, int32_t *iq);
/* the unmodulated carrier, for padding */
void m17_tx_rest(const struct m17_tx *tx, int32_t iq[2]);

#endif
