/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-m17 under test: its receiver (rx.c) and transmitter (tx.c) behind a
 * few plain functions for adapter.py. Nothing of M17 is done here.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../rx.h"
#include "../tx.h"

/* ---- transmitter: symbols and I/Q as the radio sends them ---------------- */

/* a voice stream, the symbols written or -1 */
int lt_stream(const uint8_t lsf[30], const uint8_t *pld, int n, float *sym)
{
    struct m17_tx *tx = malloc(sizeof(*tx));
    lsf_t l;
    int s;

    if (!tx || m17_tx_init(tx, 0))
        return -1;
    memcpy(&l, lsf, sizeof(l));
    s = m17_tx_stream(tx, &l, NULL, 0, sym);
    for (int i = 0; i < n; i++)
        s += m17_tx_frame(tx, pld + 16 * i, i == n - 1, sym + s);
    dsp_rs_free(&tx->rs);
    free(tx);
    return s;
}

int lt_sms(const uint8_t lsf[30], const char *text, float *sym)
{
    struct m17_tx *tx = malloc(sizeof(*tx));
    lsf_t l;
    int s;

    if (!tx || m17_tx_init(tx, 0))
        return -1;
    memcpy(&l, lsf, sizeof(l));
    s = m17_tx_sms(tx, &l, text, sym);
    dsp_rs_free(&tx->rs);
    free(tx);
    return s;
}

int lt_iq(const float *sym, int n, int32_t *iq)
{
    struct m17_tx *tx = malloc(sizeof(*tx));
    int k;

    if (!tx || m17_tx_init(tx, 0))
        return -1;
    k = m17_tx_iq(tx, sym, n, iq);
    dsp_rs_free(&tx->rs);
    free(tx);
    return k;
}

/* ---- receiver: what it hands to the rest of linht-m17 --------------------- */

#define MAX_FRAMES 256

struct lt_rx {
    int lsf_n;              /* LSFs delivered (calls and SMS) */
    uint8_t lsf[30];        /* the first one */
    long late_at;           /* it came from the LICH, in the frame whose syncword
                             * ended at this 48 kHz sample, -1: from an LSF frame */
    int frames;             /* stream frames handed on */
    int muted;              /* those of them not to be played */
    uint16_t fn[MAX_FRAMES];
    uint8_t pld[MAX_FRAMES][16];
    uint8_t good[MAX_FRAMES];
    int eos;                /* the last one had the end bit */
    int sms_n;
    char sms[1024];
    int pkt_len;            /* the packet assembled last, CRC included */
    uint8_t pkt[33 * 25 + 1];
};

static struct m17_rx rx;
static struct lt_rx *res;
static long voice_at;

static void on_fields(void *u, const lsf_t *l, const char *sms)
{
    (void)u;
    if (res->lsf_n++ == 0) {
        memcpy(res->lsf, l, 30);
        res->late_at = rx.call && rx.sig_bad ? rx.sync : -1; /* sig_bad: late entry */
    }
    if (sms) {
        res->sms_n++;
        snprintf(res->sms, sizeof(res->sms), "%s", sms);
    }
}

static void on_voice(void *u, const uint8_t c2[16], bool good)
{
    int i = res->frames;

    (void)u;
    if (i >= MAX_FRAMES)
        return;
    res->fn[i] = (rx.next_fn - 1) & 0x7FFF;
    memcpy(res->pld[i], c2, 16);
    res->good[i] = good;
    res->frames++;
    res->muted += !good;
    voice_at = rx.n;
}

static void on_call(void *u, const lsf_t *l, int frames)
{
    (void)u;
    (void)frames;
    /* rx.c ends the call in the same step as a frame with the end bit, at an
     * EOT or a lost lock later */
    if (!l && res->frames && res->good[res->frames - 1] && rx.n == voice_at) {
        res->eos = 1;
        res->fn[res->frames - 1] |= 0x8000;
    }
}

int lt_rx_run(const int32_t *iq, int n, struct lt_rx *out)
{
    struct m17_rx_cb cb = { on_fields, on_voice, on_call, NULL };

    memset(out, 0, sizeof(*out));
    res = out;
    voice_at = -1;
    if (m17_rx_init(&rx, &cb, NULL))
        return -1;
    m17_rx_iq(&rx, iq, (unsigned)n);
    m17_rx_reset(&rx);
    out->pkt_len = rx.pkt_len;
    memcpy(out->pkt, rx.pkt, sizeof(out->pkt));
    m17_rx_free(&rx);
    return 0;
}

int lt_rx_size(void)
{
    return (int)sizeof(struct lt_rx);
}
