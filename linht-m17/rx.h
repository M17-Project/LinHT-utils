/* SPDX-License-Identifier: GPL-3.0-or-later */
/* linht-m17: the M17 receiver, from 125 kS/s I/Q to frames */
#ifndef LINHT_M17_RX_H
#define LINHT_M17_RX_H

#include <stdbool.h>
#include <stdint.h>
#include <complex.h>
#include <m17.h>

#include "dsp.h"
#include "m17crypt.h"
#include "m17sig.h"

#define RX_RATE 125000
#define RX_RING 4096 /* 48 kHz samples kept, more than a frame (1920) */
#define RX_CAND 8    /* syncwords waiting for their payload when unlocked */

/* the end of a signed stream (M17 spec 2.2.0, Digital Signatures) */
enum { RXSIG_READY,       /* all there: hash, sig and auth to verify */
       RXSIG_MISSING,     /* the stream ended before all 4 signature frames */
       RXSIG_UNVERIFIED   /* not all frames received well: late entry, a lost
                           * frame or one with errors, it cannot be checked */
};
struct m17_rx_sig {
    int status;
    uint8_t hash[M17SIG_HASH_LEN];
    uint8_t sig[M17SIG_SIG_LEN];
    uint8_t auth[M17SIG_PAYLOAD_LEN];
    bool have_auth;
};

struct m17_rx_cb {
    /* a call starts or its LSF changes, or an SMS came (sms not NULL) */
    void (*fields)(void *user, const lsf_t *lsf, const char *sms);
    /* two Codec2 3200 frames, good false when they are to be muted */
    void (*voice)(void *user, const uint8_t c2[16], bool good);
    /* a call starts (lsf) or ends (NULL, frames received), may be NULL */
    void (*call)(void *user, const lsf_t *lsf, int frames);
    /* a signed call ended, before call(NULL), may be NULL */
    void (*sig)(void *user, const struct m17_rx_sig *s);
    /* the Link Setup Data as received: at the start of a call, after call(),
     * and again from every complete LICH (6 frames), with the block of a
     * multi-block Text Data META that is its turn, may be NULL */
    void (*meta)(void *user, const lsf_t *lsf);
    /* an encrypted call starts: the key to decrypt it with, false none.
     * May be NULL: then encrypted voice stays muted */
    bool (*key)(void *user, struct m17_key *k);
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
    struct m17_rx_cand {
        long at;
        int type;
        float r, g, d;
    } q[RX_CAND]; /* oldest first */
    int qn;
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

    /* the signature of a signed call: the stream hash from FN 0 */
    bool sig_on, sig_bad;
    uint16_t sig_next;
    uint8_t sig_have; /* bit 0 the Authentication Frame, 1..4 the signature */
    uint8_t sig_auth[M17SIG_PAYLOAD_LEN], sig_buf[M17SIG_SIG_LEN];
    m17sig_ctx_t sig; /* holds pointers into itself: struct m17_rx stays put */
    /* an encrypted call: decrypted with the key of cb.key if it fits */
    struct m17_crypt cry;
    int crypt; /* 0 clear, 1 decrypted, -1 encrypted, no fitting key */
};

int m17_rx_init(struct m17_rx *rx, const struct m17_rx_cb *cb, void *user);
void m17_rx_free(struct m17_rx *rx);
/* interleaved I/Q, full scale int32 */
void m17_rx_iq(struct m17_rx *rx, const int32_t *iq, unsigned frames);
/* lock lost or the stream stopped: end what is going on */
void m17_rx_reset(struct m17_rx *rx);

/* the log line format of gr-m17: "[M17_DEC] RX start",
 * "[M17_DEC] FN xxxx ... e=" and "[M17_DEC] RX end" */
void say(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
extern int verbose;

#endif
