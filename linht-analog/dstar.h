/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * D-STAR (DV) on the FM discriminator: signalling only. The header (own
 * callsign with its suffix, your callsign, both repeaters, the flags) and
 * the 20 characters of the slow data text message. The voice (AMBE) is not
 * decoded, its frames only keep a call going.
 *
 * - GMSK at 4800 bit/s, here two levels on the discriminator, the bits
 *   of each byte least significant first.
 * - The header after its frame sync: 660 bits scrambled (x^7 + x^4 + 1
 *   from all ones), interleaved (24 columns, 28 rows in the first 12 and
 *   27 in the others), convolutional K = 3 (taps 1+D+D^2 and 1+D^2), 41
 *   bytes with a CRC-CCITT (reflected, from 0xFFFF, inverted).
 * - Then frames of 96 bits (72 voice, 24 slow data), the slow data of
 *   every 21st the data sync. The slow data XORed with 0x70 0x4F 0x93,
 *   two frames a block of 6 bytes: a type (0x40 to 0x43: text, 5
 *   characters each) and 5 bytes.
 * - An end pattern closes the transmission.
 * The layouts follow MMDVM's firmware and MMDVMHost (G4KLX, GPL-2.0 or
 * later), the test checks against their encoders.
 */
#ifndef DSTAR_H
#define DSTAR_H

#include "dvfec.h"
#include "fsk4.h"

#define DSTAR_END_S 1.0 /* no data sync this long (one comes every 420 ms) */

enum { DSTAR_EV_CALL, DSTAR_EV_TEXT, DSTAR_EV_END };
enum { DS_HDR, DS_DATA, DS_END };

struct dstar_ev {
    int type;
    char my[16], your[12], rpt1[12], rpt2[12];  /* my: CALL/SUFX */
    int flags;
    char text[24];
};

typedef void (*dstar_cb)(void *user, const struct dstar_ev *e);

struct dstar {
    dstar_cb cb;
    void *user;
    struct fsk4 f;
    int pend;                /* 0 none, 1 header, 2 slow data after a data sync */
    double p_at;
    float p_pol, p_lev, p_dc;
    int next;                /* the next frame whose slow data is read (1..20) */
    uint8_t blk[6];
    /* the call */
    bool call, said, text_said;
    double last;
    struct dstar_ev hdr;
    char text[21];
    int have;                /* bits: text blocks there */
    unsigned headers, bad;
};

/* the 24 bits of a sync, first bit first, packed high bit first */
static inline void dstar_pat(struct fsk4 *f, int k, const char *bits)
{
    uint8_t b[3] = { 0, 0, 0 };
    for (int i = 0; i < 24; i++)
        if (bits[i] == '1')
            b[i / 8] |= (uint8_t)(0x80 >> (i % 8));
    fsk4_pattern(f, k, b, 24);
}

static inline void dstar_init(struct dstar *d, double fs, dstar_cb cb, void *user)
{
    memset(d, 0, sizeof(*d));
    d->cb = cb;
    d->user = user;
    fsk4_init(&d->f, fs, 4800, true, 0.90f);
    /* the average over a symbol, not a Gaussian (MMDVM's) or the GMSK pulse
     * itself: both decoded fewer headers near the threshold, in software
     * and on the air (2026-12-29) */
    dstar_pat(&d->f, DS_HDR, "010101010111011001010000");  /* bit sync, frame sync */
    dstar_pat(&d->f, DS_DATA, "101010101011010001101000"); /* data sync */
    dstar_pat(&d->f, DS_END, "101010100001001101011110");  /* the end of the end pattern */
    d->f.npat = 3;
}

static inline void dstar_emit(struct dstar *d, int type)
{
    struct dstar_ev e = d->hdr;
    e.type = type;
    memcpy(e.text, d->text, sizeof(d->text));
    if (d->cb)
        d->cb(d->user, &e);
}

static inline void dstar_end(struct dstar *d)
{
    if (d->call && d->said)
        dstar_emit(d, DSTAR_EV_END);
    d->call = d->said = d->text_said = false;
    d->have = 0;
    memset(&d->hdr, 0, sizeof(d->hdr));
    memset(d->text, 0, sizeof(d->text));
}

/* the header: 660 air bits after the frame sync */
static inline void dstar_header(struct dstar *d, const uint8_t *air)
{
    uint8_t a[660], coded[660], bits[330], h[42];
    uint32_t st = 0x7F;
    for (int k = 0; k < 660; k++) { /* descramble */
        uint8_t s = (uint8_t)((st >> 6 ^ st >> 3) & 1);
        st = ((st << 1) | s) & 0x7F;
        a[k] = air[k] ^ s;
    }
    for (int i = 0; i < 660; i++) { /* deinterleave */
        int c = i % 24, r = i / 24;
        coded[i] = a[(c < 12 ? c * 28 : 336 + (c - 12) * 27) + r];
    }
    dv_viterbi(coded, 330, 3, 0x7, 0x5, bits);
    for (int j = 0; j < 41; j++) { /* least significant bit first */
        h[j] = 0;
        for (int b = 0; b < 8; b++)
            h[j] |= (uint8_t)(bits[8 * j + b] << b);
    }
    uint16_t crc = 0xFFFF;
    for (int i = 0; i < 39; i++) {
        crc ^= h[i];
        for (int b = 0; b < 8; b++)
            crc = (uint16_t)(crc & 1 ? (crc >> 1) ^ 0x8408 : crc >> 1);
    }
    crc = (uint16_t)~crc;
    if (h[39] != (crc & 0xFF) || h[40] != (crc >> 8)) {
        d->bad++;
        return;
    }
    d->headers++;
    if (d->call)
        dstar_end(d);
    char my[12], sfx[8];
    dv_call(h + 27, 8, my, sizeof(my));
    dv_call(h + 35, 4, sfx, sizeof(sfx));
    snprintf(d->hdr.my, sizeof(d->hdr.my), "%s%s%s", my, sfx[0] ? "/" : "", sfx);
    dv_call(h + 19, 8, d->hdr.your, sizeof(d->hdr.your));
    dv_call(h + 11, 8, d->hdr.rpt1, sizeof(d->hdr.rpt1));
    dv_call(h + 3, 8, d->hdr.rpt2, sizeof(d->hdr.rpt2));
    d->hdr.flags = h[0];
    d->call = d->said = true;
    d->last = (double)d->f.n / d->f.fs;
    dstar_emit(d, DSTAR_EV_CALL);
}

/* 24 bits of slow data of frame k after a data sync */
static inline void dstar_slow(struct dstar *d, int k, const uint8_t *bits)
{
    static const uint8_t scr[3] = { 0x70, 0x4F, 0x93 };
    uint8_t by[3];
    for (int j = 0; j < 3; j++) {
        by[j] = 0;
        for (int b = 0; b < 8; b++)
            by[j] |= (uint8_t)(bits[8 * j + b] << b);
        by[j] ^= scr[j];
    }
    memcpy(d->blk + (k % 2 ? 0 : 3), by, 3); /* frames 1 and 2, 3 and 4, ... */
    if (k % 2)
        return;
    if ((d->blk[0] & 0xF0) == 0x40) { /* text, block 0 to 3 */
        int n = d->blk[0] & 3;
        for (int i = 0; i < 5; i++)
            d->text[5 * n + i] = d->blk[1 + i] >= 32 && d->blk[1 + i] < 127 ? (char)d->blk[1 + i] : ' ';
        d->have |= 1 << n;
        if (d->have == 15 && !d->text_said && d->said) {
            int e = 20;
            while (e > 0 && d->text[e - 1] == ' ')
                e--;
            d->text[e] = '\0';
            d->text_said = true;
            if (e)
                dstar_emit(d, DSTAR_EV_TEXT);
        }
    }
}

static inline void dstar_push(struct dstar *d, float x)
{
    if (fsk4_push(&d->f, x)) {
        int k = d->f.kind;
        if (k == DS_HDR) {
            d->pend = 1;
        } else if (k == DS_DATA) {
            d->pend = 2;
            d->next = 1;
            if (d->call)
                d->last = (double)d->f.n / d->f.fs;
        } else if (k == DS_END) {
            d->pend = 0;
            dstar_end(d);
        }
        d->p_at = d->f.at, d->p_pol = d->f.pol, d->p_lev = d->f.lev, d->p_dc = d->f.dc;
    }
    if (d->pend == 1 && fsk4_now(&d->f) >= d->p_at + 660 * d->f.sps + 2) {
        uint8_t air[660];
        fsk4_bits(&d->f, d->p_at, 1, 660, d->p_pol, d->p_lev, d->p_dc, air);
        dstar_header(d, air);
        d->pend = 2; /* the frames after it: the first one carries the data sync */
        d->p_at += 660 * d->f.sps + 96 * d->f.sps;
        d->next = 1;
    }
    if (d->pend == 2 && d->next <= 20 && fsk4_now(&d->f) >= d->p_at + 96 * d->next * d->f.sps + 2) {
        uint8_t bits[24];
        fsk4_bits(&d->f, d->p_at, 96 * d->next - 23, 24, d->p_pol, d->p_lev, d->p_dc, bits);
        dstar_slow(d, d->next, bits);
        if (++d->next > 20)
            d->pend = 0;
    }
    if (d->f.n % 2500 == 0 && d->call && (double)d->f.n / d->f.fs - d->last > DSTAR_END_S)
        dstar_end(d);
}

#endif
