/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dPMR (ETSI TS 102 490, mode 1 voice) on the FM discriminator: signalling
 * only. The called and the calling ID, the colour code, the communication
 * mode, emergency. The voice (AMBE) is not decoded.
 *
 * - 4FSK at 2400 symbols/s on 6.25 kHz, voice in frame pairs of 160 ms:
 *   FS2 (12 symbols), CCH (72 bits), 4 x 72 bits of voice, the channel code
 *   (12 symbols, the colour code), CCH, 4 x 72 bits of voice. FS3 ends.
 * - CCH: scrambled (x^9 + x^5 + 1 from all ones), interleaved 12 x 6,
 *   6 x Hamming(12,8): 48 bits, the frame number (0 to 3), 12 bits of an
 *   ID, communication mode, version, format, emergency, slow data, a CRC-7
 *   (x^7 + x^3 + 1). Frames 0 and 1 carry the called ID, 2 and 3 the
 *   calling ID, 12 bits each.
 * - An ID is 24 bits, shown as its 7 digits in base 11 (10 is "*").
 * The layouts, the codes and the channel codes of the 64 colour codes
 * follow dsd-fme (DSD Author, ISC licence: permission to use, copy,
 * modify and distribute with or without fee, provided the copyright
 * notice and this permission notice appear in all copies, see
 * https://github.com/lwvmobile/dsd-fme), the test checks against its
 * decoding functions.
 */
#ifndef DPMR_H
#define DPMR_H

#include "dvfec.h"
#include "fsk4.h"

#define DPMR_END_S 0.5

enum { DPMR_EV_CALL, DPMR_EV_END };
enum { DP_FS2, DP_FS3 };

struct dpmr_ev {
    int type;
    char called[8], calling[8]; /* "" not known yet */
    int cc;                     /* colour code, -1 not known */
    int mode;                   /* communication mode */
    bool emergency;
};

typedef void (*dpmr_cb)(void *user, const struct dpmr_ev *e);

static const uint32_t dpmr_ccode[64] = {
    0x575F77, 0x577577, 0x57DD75, 0x57F775, 0x55577D, 0x557D7D, 0x55D57F, 0x55FF7F, 0x5F555F, 0x5F7F5F, 0x5FD75D,
    0x5FFD5D, 0x5D5D55, 0x5D7755, 0x5DDF57, 0x5DF557, 0x775DD7, 0x7777D7, 0x77DFD5, 0x77F5D5, 0x7555DD, 0x757FDD,
    0x75D7DF, 0x75FDDF, 0x7F57FF, 0x7F7DFF, 0x7FD5FD, 0x7FFFFD, 0x7D5FF5, 0x7D75F5, 0x7DDDF7, 0x7DF7F7, 0xD755F7,
    0xD77FF7, 0xD7D7F5, 0xD7FDF5, 0xD55DFD, 0xD577FD, 0xD5DFFF, 0xD5F5FF, 0xDF5FDF, 0xDF75DF, 0xDFDDDD, 0xDFF7DD,
    0xDD57D5, 0xDD7DD5, 0xDDD5D7, 0xDDFFD7, 0xF75757, 0xF77D57, 0xF7D555, 0xF7FF55, 0xF55F5D, 0xF5755D, 0xF5DD5F,
    0xF5F75F, 0xFF5D7F, 0xFF777F, 0xFFDF7D, 0xFFF57D, 0xFD5575, 0xFD7F75, 0xFDD777, 0xFDFD77 };

struct dpmr {
    dpmr_cb cb;
    void *user;
    struct fsk4 f;
    bool pend;
    double p_at;
    float p_pol, p_lev, p_dc;
    bool call, said;
    double last;
    uint32_t called, calling;
    int have;            /* bits: called high, low, calling high, low */
    int cc, mode;
    bool emergency;
    double lock;         /* no sync before this sample: inside a frame pair */
    unsigned frames, bad;
};

static inline void dpmr_init(struct dpmr *d, double fs, dpmr_cb cb, void *user)
{
    /* dsd-fme's notation: 1 is +3 (dibit 01), 3 is -3 (11) */
    static const char *const sy[2] = { "113333131331", "133131333311" };
    memset(d, 0, sizeof(*d));
    d->cb = cb;
    d->user = user;
    d->cc = -1;
    fsk4_init(&d->f, fs, 2400, false, 0.92f);
    fsk4_matched(&d->f, MF_RRC);
    for (int k = 0; k < 2; k++) {
        uint8_t b[3] = { 0, 0, 0 };
        for (int i = 0; i < 12; i++)
            b[i / 4] |= (uint8_t)((sy[k][i] == '1' ? 1 : 3) << (6 - 2 * (i % 4)));
        fsk4_pattern(&d->f, k, b, 12);
    }
    d->f.npat = 2;
}

/* an ID as its 7 digits */
static inline void dpmr_id(uint32_t ai, char out[8])
{
    static const uint32_t w[7] = { 1464100, 146410, 14641, 1331, 121, 11, 1 };
    for (int i = 0; i < 7; i++) {
        uint32_t dgt = ai / w[i];
        ai %= w[i];
        out[i] = dgt == 10 ? '*' : dgt < 10 ? (char)('0' + dgt) : '?';
    }
    out[7] = '\0';
}

static inline void dpmr_emit(struct dpmr *d, int type)
{
    struct dpmr_ev e = { .type = type, .cc = d->cc, .mode = d->mode, .emergency = d->emergency };
    if ((d->have & 3) == 3)
        dpmr_id(d->called, e.called);
    if ((d->have & 12) == 12)
        dpmr_id(d->calling, e.calling);
    if (d->cb)
        d->cb(d->user, &e);
}

static inline void dpmr_end(struct dpmr *d)
{
    if (d->call && d->said)
        dpmr_emit(d, DPMR_EV_END);
    d->call = d->said = false;
    d->have = 0;
    d->called = d->calling = 0;
    d->emergency = false;
}

/* Hamming(12,8) of dsd-fme: the parity of 8 bits */
static inline void dpmr_h128(const uint8_t *d, uint8_t *p)
{
    p[0] = d[0] ^ d[2] ^ d[4] ^ d[5];
    p[1] = d[0] ^ d[1] ^ d[3] ^ d[5] ^ d[6];
    p[2] = d[0] ^ d[1] ^ d[2] ^ d[4] ^ d[6] ^ d[7];
    p[3] = d[1] ^ d[3] ^ d[4] ^ d[7];
}

/* one error corrected in 12 bits: false if more */
static inline bool dpmr_h128_fix(uint8_t *w)
{
    for (int flip = -1; flip < 12; flip++) {
        if (flip >= 0)
            w[flip] ^= 1;
        uint8_t p[4];
        dpmr_h128(w, p);
        if (p[0] == w[8] && p[1] == w[9] && p[2] == w[10] && p[3] == w[11])
            return true;
        if (flip >= 0)
            w[flip] ^= 1;
    }
    return false;
}

/* a CCH: 72 bits to its 48, false if the code or the CRC is wrong */
static inline bool dpmr_cch(const uint8_t *in, uint8_t *out)
{
    uint8_t s[72], m[72];
    uint32_t lfsr = 0x1FF;
    for (int i = 0; i < 72; i++) { /* descramble: x^9 + x^5 + 1 */
        s[i] = in[i] ^ (lfsr & 1);
        uint32_t t = (lfsr ^ lfsr >> 4) & 1;
        lfsr = lfsr >> 1 | t << 8;
    }
    for (int j = 0, k = 0; j < 6; j++) /* deinterleave 12 x 6 */
        for (int i = 0; i < 12; i++)
            m[k++] = s[i * 6 + j];
    for (int b = 0; b < 6; b++) {
        if (!dpmr_h128_fix(m + 12 * b))
            return false;
        memcpy(out + 8 * b, m + 12 * b, 8);
    }
    uint8_t c = 0;
    for (int i = 0; i < 41; i++)
        c = (uint8_t)((((c >> 6) & 1) ^ out[i]) ? ((c << 1) ^ 0x09) & 0x7F : (c << 1) & 0x7F);
    for (int i = 0; i < 7; i++)
        if (out[41 + i] != (c >> (6 - i) & 1))
            return false;
    return true;
}

static inline unsigned dpmr_get(const uint8_t *b, int n)
{
    unsigned v = 0;
    for (int i = 0; i < n; i++)
        v = v << 1 | b[i];
    return v;
}

/* the colour code of a channel code: the nearest of the 64 (by the first
 * bit of each dibit, the second is always 1), -1 if more than 2 are off */
static inline int dpmr_colour(const uint8_t *bits24)
{
    int best = -1, bd = 99;
    for (int c = 0; c < 64; c++) {
        int e = 0;
        for (int i = 0; i < 12; i++)
            e += bits24[2 * i] != (dpmr_ccode[c] >> (23 - 2 * i) & 1);
        if (e < bd)
            bd = e, best = c;
    }
    return bd <= 2 ? best : -1;
}

/* a frame pair: 372 symbols after FS2 */
static inline void dpmr_pair(struct dpmr *d, const uint8_t *b)
{
    const int at[2] = { 0, 192 * 2 }; /* the two CCH, in bits after the sync */
    int ok = 0;
    for (int h = 0; h < 2; h++) {
        uint8_t c[48];
        if (!dpmr_cch(b + at[h], c)) {
            d->bad++;
            continue;
        }
        ok++;
        int fn = (int)dpmr_get(c, 2);
        unsigned part = dpmr_get(c + 2, 12);
        d->mode = (int)dpmr_get(c + 14, 3);
        d->emergency = c[21];
        if (fn <= 1)
            d->called = (d->called & (fn ? 0xFFF000u : 0xFFFu)) | (fn ? part : part << 12);
        else
            d->calling = (d->calling & (fn == 3 ? 0xFFF000u : 0xFFFu)) | (fn == 3 ? part : part << 12);
        d->have |= 1 << fn;
    }
    int cc = dpmr_colour(b + 180 * 2);
    if (cc >= 0)
        d->cc = cc;
    if (!ok)
        return;
    d->frames++;
    d->call = true;
    d->last = (double)d->f.n / d->f.fs;
    if (!d->said && (d->have & 15) == 15) { /* both IDs */
        d->said = true;
        dpmr_emit(d, DPMR_EV_CALL);
    }
}

static inline void dpmr_push(struct dpmr *d, float x)
{
    /* a 12-symbol sync turns up in the voice now and then: inside a frame
     * pair (the next sync 384 symbols on) none is taken */
    if (fsk4_push(&d->f, x) && d->f.at >= d->lock) {
        if (d->f.kind == DP_FS3) {
            dpmr_end(d);
        } else {
            d->pend = true;
            d->p_at = d->f.at, d->p_pol = d->f.pol, d->p_lev = d->f.lev, d->p_dc = d->f.dc;
            d->lock = d->f.at + 378 * d->f.sps;
        }
    }
    if (d->pend && fsk4_now(&d->f) >= d->p_at + 372 * d->f.sps + 2) {
        uint8_t b[744];
        d->pend = false;
        fsk4_bits(&d->f, d->p_at, 1, 372, d->p_pol, d->p_lev, d->p_dc, b);
        dpmr_pair(d, b);
    }
    if (d->f.n % 2500 == 0 && d->call && (double)d->f.n / d->f.fs - d->last > DPMR_END_S)
        dpmr_end(d);
}

#endif
