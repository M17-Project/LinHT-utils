/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * DMR (ETSI TS 102 361-1/-2) on the FM discriminator of linht-analog:
 * signalling only. Who calls whom on which slot and colour code, group or
 * private, emergency, encrypted, the talker alias and the GPS position of
 * the link control, data headers and CSBKs. The voice (AMBE+2) is not
 * decoded, its bursts only keep a call going.
 *
 * - 4FSK at 4800 symbols/s: +3 = dibit 01, +1 = 00, -1 = 10, -3 = 11.
 * - The 48-bit syncs (BS and MS sourced, direct mode slot 1 and 2, voice
 *   and data) are found by correlation at the exact symbol spacing, either
 *   polarity. The outer level and the offset come from the sync itself.
 *   A data sync is the voice sync inverted, so the polarity of the
 *   receiver is learnt: from a data burst whose code and CRC are right,
 *   or from three voice bursts whose EMB is right in one polarity only.
 * - A burst: 98 bits, 10 bits slot type, 48 bits sync or EMB with 32 bits
 *   of embedded signalling, 10 bits slot type, 98 bits. A base station
 *   sends a CACH (24 bits) before each one, its TACT tells the slot.
 * - After a sync, bursts are looked for every 30 ms: voice bursts B to F
 *   have no sync, their EMB (QR 16,7,6) says the colour code and which
 *   part of the embedded LC they carry.
 * - Codes: slot type Golay(20,8) (generator 0xC75), EMB QR(16,7,6) (0x139),
 *   both with an overall parity bit, made from their polynomials here.
 *   BPTC(196,96) with Hamming(15,11,3) rows and (13,9,3) columns, RS(12,9)
 *   checked (masks 0x96 header, 0x99 terminator), CRC-CCITT for CSBKs
 *   (mask 0xA5A5) and data headers (0xCCCC), the embedded LC in Hamming
 *   (16,11,4) rows with column parity and a CRC-5, CACH TACT Hamming(7,4).
 *   The layouts and parity equations follow MMDVMHost (G4KLX, GPL-2.0 or
 *   later), the CACH that of dsd-fme, the test checks against MMDVMHost's
 *   encoders.
 */
#ifndef DMR_H
#define DMR_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "mfilt.h"

#define DMR_BAUD 4800
#define DMR_BUF 4096         /* samples kept: a burst and a half at 25 kS/s */
#define DMR_SYNC_MIN 0.90f   /* correlation coefficient of a sync (noise: about 0.2 rms) */
#define DMR_END_S 0.5        /* a call without voice bursts this long has ended */
#define DMR_PENDING 16

enum { DMR_EV_CALL, DMR_EV_END, DMR_EV_ALIAS, DMR_EV_GPS, DMR_EV_DATA, DMR_EV_CSBK };

struct dmr_ev {
    int type;
    int slot;            /* 1 or 2, 0 not known (a mobile's uplink) */
    int cc;              /* colour code */
    bool group;          /* group call, else private (unit to unit) */
    bool emergency, encrypted;
    uint32_t src, dst;
    char text[40];       /* the talker alias */
    double lat, lon;     /* GPS, degrees */
    int opcode;          /* CSBK: its opcode, data header: its format */
};

typedef void (*dmr_cb)(void *user, const struct dmr_ev *e);

/* the syncs: 24 symbols, +3 and -3 only */
enum { SY_BS_V, SY_BS_D, SY_MS_V, SY_MS_D, SY_T1_V, SY_T1_D, SY_T2_V, SY_T2_D, SY_N };
static const uint64_t dmr_sync[SY_N] = {
    0x755FD7DF75F7ull, 0xDFF57D75DF5Dull, 0x7F7D5DD57DFDull, 0xD5D7F77FD757ull,
    0x5D577F7757FFull, 0xF7FDD5DDFD55ull, 0x7DFFD5F55D5Full, 0xD7557F5FF7F5ull,
};

struct dmr_slot {
    bool call;               /* a call is going on */
    double last;             /* the last burst of it, s */
    uint32_t src, dst;
    bool group, emergency, encrypted;
    int cc;
    uint8_t emb[128];        /* the embedded LC being put together */
    int emb_state;           /* 0 none, 1..3 parts so far */
    uint8_t ta[28];          /* the talker alias blocks */
    int ta_have;             /* bits: which of the 4 blocks are there */
    bool ta_said, gps_said;
};

struct dmr_pending {
    double at;               /* the centre of the burst's last sync symbol, in samples */
    int m;                   /* bursts after the sync (0: the sync burst itself) */
    int kind;                /* the sync of the anchor */
    int slot;                /* the slot of the anchor */
    float pol, lev, dc;
};

struct dmr {
    dmr_cb cb;
    void *user;
    double fs, sps;          /* sample rate, samples per symbol */
    float buf[DMR_BUF];
    int64_t n;               /* samples so far */
    float box[8];            /* the moving average over a symbol (MF_OFF) */
    int nbox, ibox;
    float boxsum;
    struct mfilt mf;         /* the matched filter: root raised cosine 0.2 */
    float best, best_prev;   /* the sync peak being followed */
    float last_r, pk_prev, pk_next; /* the correlation around the peak (mf_peak) */
    int64_t last_n;
    double best_at;
    int best_kind, best_age;
    float best_pol, best_lev, best_dc;
    struct dmr_pending pend[DMR_PENDING];
    int npend;
    struct dmr_slot slot[3]; /* 0 not known, 1, 2 */
    double holdoff;          /* no new sync before this sample */
    int pol;                 /* the receiver's polarity, 0 not known yet */
    int pol_votes;           /* voice bursts in a row for one polarity */
    int fine;                /* samples left to search one by one (else every second) */
    float sy[SY_N][24], sy_mean[SY_N], sy_norm[SY_N]; /* the syncs as +-1, their mean, their spread */
    int sy_i[24];            /* where the 24 sync symbols are, behind the newest sample */
    float sy_w[24];          /* and the weight of the newer of the two samples around each */
    unsigned syncs, bursts;
};

/* ---- codes ---- */

static inline int dmr_pop(uint32_t v)
{
    return __builtin_popcount(v);
}

static inline uint32_t dmr_rem(uint32_t v, int deg, uint32_t g)
{
    for (int b = 31; b >= deg; b--)
        if (v >> b & 1)
            v ^= g << (b - deg);
    return v;
}

/* the 20-bit Golay codeword of 8 bits, the 16-bit QR codeword of 7 */
static inline uint32_t dmr_golay_enc(uint32_t d)
{
    uint32_t r = dmr_rem(d << 11, 11, 0xC75), w = (d << 11) | r;
    return (w << 1) | (dmr_pop(w) & 1);
}

static inline uint32_t dmr_qr_enc(uint32_t d)
{
    uint32_t r = dmr_rem(d << 8, 8, 0x139), w = (d << 8) | r;
    return (w << 1) | (dmr_pop(w) & 1);
}

/* the nearest codeword: its data, -1 if more than maxerr bits are wrong */
static inline int dmr_nearest(int n, int bits, uint32_t w, int maxerr, int (*enc)(int))
{
    int best = -1, bd = 99;
    for (int d = 0; d < n; d++) {
        int e = dmr_pop(((uint32_t)enc(d) ^ w) & ((1u << bits) - 1));
        if (e < bd)
            bd = e, best = d;
    }
    return bd <= maxerr ? best : -1;
}

static inline int dmr_golay_e(int d) { return (int)dmr_golay_enc((uint32_t)d); }
static inline int dmr_qr_e(int d) { return (int)dmr_qr_enc((uint32_t)d); }

/* Hamming codes of DMR: the parity of a row from its data, as MMDVMHost */
static inline void dmr_h15113(const uint8_t *d, uint8_t *p)
{
    p[0] = d[0] ^ d[1] ^ d[2] ^ d[3] ^ d[5] ^ d[7] ^ d[8];
    p[1] = d[1] ^ d[2] ^ d[3] ^ d[4] ^ d[6] ^ d[8] ^ d[9];
    p[2] = d[2] ^ d[3] ^ d[4] ^ d[5] ^ d[7] ^ d[9] ^ d[10];
    p[3] = d[0] ^ d[1] ^ d[2] ^ d[4] ^ d[6] ^ d[7] ^ d[10];
}

static inline void dmr_h1393(const uint8_t *d, uint8_t *p)
{
    p[0] = d[0] ^ d[1] ^ d[3] ^ d[5] ^ d[6];
    p[1] = d[0] ^ d[1] ^ d[2] ^ d[4] ^ d[6] ^ d[7];
    p[2] = d[0] ^ d[1] ^ d[2] ^ d[3] ^ d[5] ^ d[7] ^ d[8];
    p[3] = d[0] ^ d[2] ^ d[4] ^ d[5] ^ d[8];
}

static inline void dmr_h16114(const uint8_t *d, uint8_t *p)
{
    dmr_h15113(d, p);
    p[4] = d[0] ^ d[2] ^ d[5] ^ d[6] ^ d[8] ^ d[9] ^ d[10];
}

/* one error corrected: a codeword of n bits, k data bits, the parity of
 * the data by f. True if it is right now */
static inline bool dmr_hfix(uint8_t *w, int n, int k, void (*f)(const uint8_t *, uint8_t *))
{
    uint8_t p[8];
    f(w, p);
    bool ok = true;
    for (int i = k; i < n; i++)
        ok &= p[i - k] == w[i];
    if (ok)
        return true;
    for (int b = 0; b < n; b++) {
        w[b] ^= 1;
        f(w, p);
        ok = true;
        for (int i = k; i < n; i++)
            ok &= p[i - k] == w[i];
        if (ok)
            return true;
        w[b] ^= 1;
    }
    return false;
}

static inline void dmr_h74(const uint8_t *d, uint8_t *p)
{
    p[0] = d[0] ^ d[1] ^ d[2];
    p[1] = d[1] ^ d[2] ^ d[3];
    p[2] = d[0] ^ d[1] ^ d[3];
}

/* BPTC(196,96): the 196 bits of a burst (98 + 98) to 12 bytes, false if
 * the rows or columns cannot be made right */
static inline bool dmr_bptc(const uint8_t *raw, uint8_t out[12])
{
    uint8_t m[196];
    for (int a = 0; a < 196; a++)
        m[a] = raw[(a * 181) % 196];
    for (int pass = 0; pass < 5; pass++) {
        bool fixed = false;
        for (int c = 0; c < 15; c++) {
            uint8_t col[13];
            for (int r = 0; r < 13; r++)
                col[r] = m[1 + c + 15 * r];
            uint8_t before[13];
            memcpy(before, col, 13);
            dmr_hfix(col, 13, 9, dmr_h1393);
            if (memcmp(before, col, 13)) {
                fixed = true;
                for (int r = 0; r < 13; r++)
                    m[1 + c + 15 * r] = col[r];
            }
        }
        for (int r = 0; r < 9; r++) {
            uint8_t before[15];
            memcpy(before, m + 1 + 15 * r, 15);
            dmr_hfix(m + 1 + 15 * r, 15, 11, dmr_h15113);
            fixed |= memcmp(before, m + 1 + 15 * r, 15) != 0;
        }
        if (!fixed)
            break;
    }
    /* still right? */
    for (int r = 0; r < 9; r++) {
        uint8_t p[4];
        dmr_h15113(m + 1 + 15 * r, p);
        if (memcmp(p, m + 1 + 15 * r + 11, 4))
            return false;
    }
    uint8_t bits[96];
    int k = 0;
    for (int a = 4; a <= 11; a++)
        bits[k++] = m[a];
    for (int r = 1; r < 9; r++)
        for (int a = 1 + 15 * r; a <= 11 + 15 * r; a++)
            bits[k++] = m[a];
    for (int i = 0; i < 12; i++) {
        out[i] = 0;
        for (int b = 0; b < 8; b++)
            out[i] = (uint8_t)(out[i] << 1 | bits[i * 8 + b]);
    }
    return true;
}

/* RS(12,9) over GF(256), 0x11D: the three parity bytes of the LC */
static inline uint8_t dmr_gmul(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    while (b) {
        if (b & 1)
            r ^= a;
        a = (uint8_t)((a << 1) ^ (a & 0x80 ? 0x1D : 0));
        b >>= 1;
    }
    return r;
}

static inline bool dmr_rs129_ok(const uint8_t *in)
{
    static const uint8_t poly[3] = { 64, 56, 14 };
    uint8_t p[3] = { 0, 0, 0 };
    for (int i = 0; i < 9; i++) {
        uint8_t f = in[i] ^ p[2];
        p[2] = p[1] ^ dmr_gmul(poly[2], f);
        p[1] = p[0] ^ dmr_gmul(poly[1], f);
        p[0] = dmr_gmul(poly[0], f);
    }
    return in[9] == p[2] && in[10] == p[1] && in[11] == p[0];
}

/* CRC-CCITT, 0x1021, from 0, inverted, the last two bytes */
static inline bool dmr_crc16_ok(const uint8_t *d, int n)
{
    uint16_t c = 0;
    for (int i = 0; i < n - 2; i++) {
        c ^= (uint16_t)(d[i] << 8);
        for (int b = 0; b < 8; b++)
            c = (uint16_t)(c & 0x8000 ? (c << 1) ^ 0x1021 : c << 1);
    }
    c = (uint16_t)~c;
    return d[n - 2] == (c >> 8) && d[n - 1] == (c & 0xFF);
}

/* ---- the link control ---- */

static inline void dmr_emit(struct dmr *d, struct dmr_ev *e)
{
    if (d->cb)
        d->cb(d->user, e);
}

static inline void dmr_end(struct dmr *d, int s)
{
    struct dmr_slot *sl = &d->slot[s];
    if (!sl->call)
        return;
    struct dmr_ev e = { .type = DMR_EV_END, .slot = s, .cc = sl->cc, .group = sl->group, .src = sl->src, .dst = sl->dst };
    sl->call = false;
    sl->emb_state = 0;
    dmr_emit(d, &e);
}

/* the talker alias so far, if it is whole */
static inline void dmr_alias(struct dmr *d, int s)
{
    struct dmr_slot *sl = &d->slot[s];
    if (!(sl->ta_have & 1) || sl->ta_said)
        return;
    int fmt = sl->ta[0] >> 6 & 3, len = sl->ta[0] >> 1 & 31;
    int need = fmt == 0 ? 7 + 7 * len : fmt == 3 ? 8 + 16 * len : 8 + 8 * len; /* bits */
    int blocks = (need + 55) / 56;
    if (blocks > 4 || len == 0)
        return;
    for (int b = 0; b < blocks; b++)
        if (!(sl->ta_have >> b & 1))
            return;
    struct dmr_ev e = { .type = DMR_EV_ALIAS, .slot = s, .cc = sl->cc, .src = sl->src, .dst = sl->dst, .group = sl->group };
    int k = 0;
    if (fmt == 0) { /* 7-bit characters from bit 7 of the first byte on */
        for (int c = 0; c < len && k < (int)sizeof(e.text) - 1; c++) {
            int v = 0;
            for (int b = 0; b < 7; b++) {
                int pos = 7 + c * 7 + b;
                v = v << 1 | (sl->ta[pos / 8] >> (7 - pos % 8) & 1);
            }
            e.text[k++] = (char)v;
        }
    } else if (fmt == 3) { /* UTF-16: what is ASCII of it */
        for (int c = 0; c < len && k < (int)sizeof(e.text) - 1; c++) {
            int hi = sl->ta[1 + 2 * c], lo = sl->ta[2 + 2 * c];
            e.text[k++] = (char)(hi == 0 && lo >= 32 && lo < 127 ? lo : '?');
        }
    } else { /* ISO 8859-1 or UTF-8: the bytes */
        for (int c = 0; c < len && k < (int)sizeof(e.text) - 1; c++)
            e.text[k++] = (char)sl->ta[1 + c];
    }
    e.text[k] = '\0';
    for (int i = 0; i < k; i++) /* one line */
        if ((unsigned char)e.text[i] < 32 || e.text[i] == 127)
            e.text[i] = ' ';
    sl->ta_said = true;
    dmr_emit(d, &e);
}

/* a full LC (9 bytes): a call, an alias block, a GPS position */
static inline void dmr_lc(struct dmr *d, int s, int cc, const uint8_t *lc, bool header)
{
    struct dmr_slot *sl = &d->slot[s];
    int flco = lc[0] & 0x3F, fid = lc[1];
    uint32_t dst = (uint32_t)lc[3] << 16 | lc[4] << 8 | lc[5], src = (uint32_t)lc[6] << 16 | lc[7] << 8 | lc[8];

    if ((flco == 0 || flco == 3) && fid == 0) { /* group or unit to unit voice */
        bool group = flco == 0, em = lc[2] & 0x80, enc = lc[2] & 0x40;
        if (sl->call && sl->src == src && sl->dst == dst && sl->group == group)
            return;
        if (sl->call)
            dmr_end(d, s);
        memset(sl, 0, sizeof(*sl));
        sl->call = true;
        sl->src = src, sl->dst = dst, sl->group = group, sl->emergency = em, sl->encrypted = enc, sl->cc = cc;
        sl->last = (double)d->n / d->fs;
        struct dmr_ev e = { .type = DMR_EV_CALL, .slot = s, .cc = cc, .group = group, .emergency = em,
                            .encrypted = enc, .src = src, .dst = dst };
        dmr_emit(d, &e);
        (void)header;
        return;
    }
    if (!sl->call || fid != 0)
        return;
    if (flco >= 4 && flco <= 7) { /* talker alias: the header, blocks 1 to 3 */
        memcpy(sl->ta + 7 * (flco - 4), lc + 2, 7);
        sl->ta_have |= 1 << (flco - 4);
        dmr_alias(d, s);
    } else if (flco == 8 && !sl->gps_said) { /* GPS info */
        int32_t lon = (int32_t)((uint32_t)(lc[2] & 1) << 31 | (uint32_t)lc[3] << 23 | (uint32_t)lc[4] << 15 | (uint32_t)lc[5] << 7) >> 7;
        int32_t lat = (int32_t)((uint32_t)lc[6] << 24 | (uint32_t)lc[7] << 16 | (uint32_t)lc[8] << 8) >> 8;
        struct dmr_ev e = { .type = DMR_EV_GPS, .slot = s, .cc = cc, .src = sl->src, .dst = sl->dst, .group = sl->group,
                            .lon = lon * (360.0 / 33554432.0), .lat = lat * (180.0 / 16777216.0) };
        if (fabs(e.lat) <= 90 && fabs(e.lon) <= 180) {
            sl->gps_said = true;
            dmr_emit(d, &e);
        }
    }
}

/* the embedded LC of voice bursts B to E: 32 bits with its LCSS */
static inline void dmr_embedded(struct dmr *d, int s, int cc, int lcss, const uint8_t *bits32)
{
    struct dmr_slot *sl = &d->slot[s];
    if (lcss == 1) {
        memcpy(sl->emb, bits32, 32);
        sl->emb_state = 1;
        return;
    }
    if (lcss == 3 && (sl->emb_state == 1 || sl->emb_state == 2)) {
        memcpy(sl->emb + 32 * sl->emb_state, bits32, 32);
        sl->emb_state++;
        return;
    }
    if (lcss != 2 || sl->emb_state != 3) {
        if (lcss != 0)
            sl->emb_state = 0;
        return;
    }
    memcpy(sl->emb + 96, bits32, 32);
    sl->emb_state = 0;
    uint8_t m[128];
    for (int a = 0, b = 0; a < 128; a++) { /* packed downwards in columns */
        m[b] = sl->emb[a];
        b += 16;
        if (b > 127)
            b -= 127;
    }
    for (int r = 0; r < 7; r++)
        if (!dmr_hfix(m + 16 * r, 16, 11, dmr_h16114))
            return;
    for (int c = 0; c < 16; c++) {
        int p = 0;
        for (int r = 0; r < 8; r++)
            p ^= m[c + 16 * r];
        if (p)
            return;
    }
    uint8_t bits[72];
    int k = 0;
    static const int from[7] = { 0, 16, 32, 48, 64, 80, 96 }, len[7] = { 11, 11, 10, 10, 10, 10, 10 };
    for (int r = 0; r < 7; r++)
        for (int i = 0; i < len[r]; i++)
            bits[k++] = m[from[r] + i];
    int crc = m[42] << 4 | m[58] << 3 | m[74] << 2 | m[90] << 1 | m[106];
    uint8_t lc[9];
    unsigned sum = 0;
    for (int i = 0; i < 9; i++) {
        lc[i] = 0;
        for (int b = 0; b < 8; b++)
            lc[i] = (uint8_t)(lc[i] << 1 | bits[i * 8 + b]);
        sum += lc[i];
    }
    if ((int)(sum % 31) != crc)
        return;
    dmr_lc(d, s, cc, lc, false);
}

/* ---- a burst ---- */

/* 132 dibits to 264 bits */
static inline void dmr_bits(const uint8_t *dib, int n, uint8_t *bits)
{
    for (int i = 0; i < n; i++) {
        bits[2 * i] = dib[i] >> 1 & 1;
        bits[2 * i + 1] = dib[i] & 1;
    }
}

/* a burst with a data sync: its slot type, then its block */
static inline bool dmr_data(struct dmr *d, int s, const uint8_t *b)
{
    uint32_t w = 0;
    for (int i = 0; i < 10; i++)
        w = w << 1 | b[98 + i];
    for (int i = 0; i < 10; i++)
        w = w << 1 | b[156 + i];
    int st = dmr_nearest(256, 20, w, 3, dmr_golay_e);
    if (st < 0)
        return false;
    int cc = st >> 4, dt = st & 15;
    uint8_t raw[196], x[12];
    memcpy(raw, b, 98);
    memcpy(raw + 98, b + 166, 98);
    if (dt > 6 || !dmr_bptc(raw, x))
        return false;
    struct dmr_slot *sl = &d->slot[s];
    if (dt == 1 || dt == 2) { /* voice LC header, terminator */
        uint8_t mask = dt == 1 ? 0x96 : 0x99;
        x[9] ^= mask, x[10] ^= mask, x[11] ^= mask;
        if (!dmr_rs129_ok(x))
            return false;
        if (dt == 1) {
            dmr_lc(d, s, cc, x, true);
        } else {
            dmr_lc(d, s, cc, x, false); /* a late start: the call first */
            dmr_end(d, s);
        }
        return true;
    }
    if (dt == 3 || dt == 6) { /* CSBK, data header */
        uint16_t mask = dt == 3 ? 0xA5A5 : 0xCCCC;
        x[10] ^= (uint8_t)(mask >> 8), x[11] ^= (uint8_t)mask;
        if (!dmr_crc16_ok(x, 12))
            return false;
        struct dmr_ev e = { .slot = s, .cc = cc };
        if (dt == 3) {
            e.type = DMR_EV_CSBK;
            e.opcode = x[0] & 0x3F;
            if (x[1] != 0) /* a manufacturer's CSBK: its layout is its own */
                e.opcode |= x[1] << 8;
            e.group = x[0] == 0x3D ? (x[2] & 0x40) != 0 : false;
            e.dst = (uint32_t)x[4] << 16 | x[5] << 8 | x[6];
            e.src = (uint32_t)x[7] << 16 | x[8] << 8 | x[9];
        } else {
            e.type = DMR_EV_DATA;
            e.opcode = x[0] & 0x0F;
            e.group = (x[0] & 0x80) != 0;
            e.dst = (uint32_t)x[2] << 16 | x[3] << 8 | x[4];
            e.src = (uint32_t)x[5] << 16 | x[6] << 8 | x[7];
        }
        dmr_emit(d, &e);
        return true;
    }
    (void)sl;
    return false;
}

/* a voice burst B to F: its EMB, then its part of the embedded LC */
/* the EMB of a burst without errors? (the polarity is learnt with it) */
static inline bool dmr_emb_clean(const uint8_t *b)
{
    uint32_t w = 0;
    for (int i = 0; i < 8; i++)
        w = w << 1 | b[108 + i];
    for (int i = 0; i < 8; i++)
        w = w << 1 | b[148 + i];
    return dmr_nearest(128, 16, w, 0, dmr_qr_e) >= 0;
}

static inline bool dmr_voice(struct dmr *d, int s, const uint8_t *b)
{
    uint32_t w = 0;
    for (int i = 0; i < 8; i++)
        w = w << 1 | b[108 + i];
    for (int i = 0; i < 8; i++)
        w = w << 1 | b[148 + i];
    /* one error only: noise between bursts is near some codeword often
     * (128 of 2^16, each with 17 words within one error: 3 %), and in a
     * call the colour code must be the call's */
    int e = dmr_nearest(128, 16, w, 1, dmr_qr_e);
    if (e < 0)
        return false;
    int cc = e >> 3, lcss = e & 3; /* colour code, PI, LCSS */
    struct dmr_slot *sl = &d->slot[s];
    if (sl->call && cc != sl->cc)
        return false;
    if (sl->call)
        sl->last = (double)d->n / d->fs;
    dmr_embedded(d, s, cc, lcss, b + 116);
    return true;
}

/* one burst of 264 bits on slot s (0 not known), sync: the kind of its
 * sync or -1 (a voice burst B to F) */
static inline void dmr_burst(struct dmr *d, int s, const uint8_t *b, int sync)
{
    d->bursts++;
    if (sync >= 0 && sync & 1) /* the data syncs */
        dmr_data(d, s, b);
    else if (sync >= 0) { /* voice burst A */
        if (d->slot[s].call)
            d->slot[s].last = (double)d->n / d->fs;
    } else
        dmr_voice(d, s, b);
}

/* the slot of a base station's burst: the TC of the CACH before it */
static inline int dmr_tact(const uint8_t *cach24)
{
    static const int pos[7] = { 0, 4, 8, 12, 14, 18, 22 };
    uint8_t t[7];
    for (int i = 0; i < 7; i++)
        t[i] = cach24[pos[i]];
    if (!dmr_hfix(t, 7, 4, dmr_h74))
        return 0;
    return t[1] ? 2 : 1;
}

/* ---- the demodulator ---- */

static inline float dmr_at(const struct dmr *d, double t)
{
    int64_t i = (int64_t)floor(t);
    float f = (float)(t - (double)i);
    float a = d->buf[(uint64_t)i % DMR_BUF], b = d->buf[(uint64_t)(i + 1) % DMR_BUF];
    return a + f * (b - a);
}

static inline uint8_t dmr_slice(float x, float pol, float lev, float dc)
{
    float v = (x - dc) * pol;
    return v > lev * 2 / 3 ? 1 : v > 0 ? 0 : v > -lev * 2 / 3 ? 2 : 3; /* +3 01, +1 00, -1 10, -3 11 */
}

static inline bool dmr_is_sync(const uint8_t *bits48, int *kind)
{
    for (int k = 0; k < SY_N; k++) {
        int e = 0;
        for (int i = 0; i < 48; i++)
            e += bits48[i] != (dmr_sync[k] >> (47 - i) & 1);
        if (e <= 4) {
            *kind = k;
            return true;
        }
    }
    return false;
}

/* a burst whose last sync symbol (symbol 77) is at sample t */
/* the burst in one polarity: its 288 bits (CACH and burst) */
static inline void dmr_read(struct dmr *d, const struct dmr_pending *p, float pol, uint8_t *bits)
{
    uint8_t dib[144];
    for (int k = -12; k < 132; k++)
        dib[k + 12] = dmr_slice(dmr_at(d, p->at + (k - 77) * d->sps), pol, p->lev, p->dc);
    dmr_bits(dib, 144, bits);
}

static inline void dmr_burst_at(struct dmr *d, const struct dmr_pending *p0)
{
    struct dmr_pending p = *p0;
    uint8_t bits[288], alt[288];
    if (d->pol && p.pol != d->pol) { /* the other polarity: the other kind of sync */
        p.pol = (float)d->pol;
        p.kind ^= 1;
    }
    dmr_read(d, &p, p.pol, bits);
    const uint8_t *cach = bits, *b = bits + 24;
    int kind = -1, s;
    bool sync = dmr_is_sync(b + 108, &kind);
    if (p.m > 0 && sync)
        return; /* the sync search has it */
    if (!d->pol) {
        /* the polarity not known: a data burst in one of them? */
        dmr_read(d, &p, -p.pol, alt);
        int k2 = -1;
        bool s2 = dmr_is_sync(alt + 24 + 108, &k2);
        if (sync && !(kind & 1) && s2 && (k2 & 1)) { /* try the data reading first */
            memcpy(bits, alt, sizeof(bits));
            kind = k2;
            p.pol = -p.pol;
            p.kind ^= 1;
        } else if (!sync && p.m > 0) { /* voice B to F: a clean EMB in one only */
            bool c1 = dmr_emb_clean(b), c2 = dmr_emb_clean(alt + 24);
            if (c1 != c2) {
                int v = (c1 ? 1 : -1) * (p.pol > 0 ? 1 : -1);
                d->pol_votes = (d->pol_votes > 0) == (v > 0) ? d->pol_votes + v : v;
                if (abs(d->pol_votes) >= 3)
                    d->pol = d->pol_votes > 0 ? 1 : -1;
                if (c2) {
                    memcpy(bits, alt, sizeof(bits));
                    p.pol = -p.pol;
                }
            }
        }
    }
    if (!sync)
        kind = p.kind;
    bool bs = kind == SY_BS_V || kind == SY_BS_D;
    if (bs)
        s = dmr_tact(cach);
    else if (kind >= SY_T1_V)
        s = kind <= SY_T1_D ? 1 : 2;
    else
        s = 0;
    if (!bs && p.m % 2) /* a mobile or direct mode: the other slot */
        s = s ? 3 - s : -1;
    if (s < 0)
        return;
    if (!d->pol && sync && (kind & 1)) {
        if (dmr_data(d, s, b)) /* right in this polarity: it is the radio's */
            d->pol = p.pol > 0 ? 1 : -1;
        d->bursts++;
        return;
    }
    dmr_burst(d, s, b, sync ? kind : -1);
}

static inline void dmr_init(struct dmr *d, double fs, dmr_cb cb, void *user)
{
    memset(d, 0, sizeof(*d));
    d->cb = cb;
    d->user = user;
    d->fs = fs;
    d->sps = fs / DMR_BAUD;
    d->nbox = (int)lround(d->sps);
    if (d->nbox > 8)
        d->nbox = 8;
    mf_init(&d->mf, MF_RRC, fs, DMR_BAUD);
    for (int s = 0; s < SY_N; s++) {
        float m = 0, q = 0;
        for (int k = 0; k < 24; k++) /* dibit 01 (+3) or 11 (-3): the first bit of the dibit */
            m += d->sy[s][k] = dmr_sync[s] >> (46 - 2 * k) & 2 ? -1.0f : 1.0f;
        m /= 24;
        for (int k = 0; k < 24; k++) {
            d->sy[s][k] -= m;
            q += d->sy[s][k] * d->sy[s][k];
        }
        d->sy_mean[s] = m;
        d->sy_norm[s] = sqrtf(q);
    }
    /* symbol k at now - (23 - k) sps: between buf[now - i - 1] and buf[now - i] */
    for (int k = 0; k < 24; k++) {
        double off = (23 - k) * d->sps;
        int i = (int)floor(off);
        d->sy_i[k] = i;
        d->sy_w[k] = (float)(1 - (off - i));
    }
}

/* the calls that went quiet end */
static inline void dmr_quiet(struct dmr *d)
{
    double now = (double)d->n / d->fs;
    for (int s = 0; s < 3; s++)
        if (d->slot[s].call && now - d->slot[s].last > DMR_END_S)
            dmr_end(d, s);
}

/* one discriminator sample */
static inline void dmr_push(struct dmr *d, float x)
{
#ifdef MF_OFF /* the average over a symbol, for comparisons */
    d->boxsum += x - d->box[d->ibox];
    d->box[d->ibox] = x;
    d->ibox = (d->ibox + 1) % d->nbox;
    d->buf[(uint64_t)d->n % DMR_BUF] = d->boxsum / d->nbox;
#else /* the matched filter (mfilt.h): with the transmitter's a raised cosine */
    d->buf[(uint64_t)d->n % DMR_BUF] = mf_push(&d->mf, x);
#endif
    /* times are indices of buf: the lag of the filter is the same for all */
    double now = (double)d->n;
    d->n++;

    /* the sync: 24 symbols at their spacing, the newest the last */
    /* every second sample is enough to see a sync coming (half a sample
     * off its peak it still correlates above 0.9), then one by one */
    bool look = d->fine > 0 || !(d->n & 1);
    if (d->fine > 0)
        d->fine--;
    if (look && d->n > (int64_t)(30 * d->sps) && now >= d->holdoff) {
        float v[24], sv = 0, q = 0;
        for (int k = 0; k < 24; k++) { /* the fixed spacing: no floor per sample */
            float a = d->buf[(uint64_t)(d->n - 2 - d->sy_i[k]) % DMR_BUF], b = d->buf[(uint64_t)(d->n - 1 - d->sy_i[k]) % DMR_BUF];
            v[k] = a + d->sy_w[k] * (b - a);
            sv += v[k];
        }
        float mean = sv / 24;
        for (int k = 0; k < 24; k++) {
            v[k] -= mean;
            q += v[k] * v[k];
        }
        /* the correlation coefficient with each voice sync, either sign: a
         * data sync is the voice sync inverted, the polarity tells them apart */
        int bk = -1;
        float bc = 0, bn = 0;
        for (int s = 0; s < SY_N && q > 1e-12f; s += 2) {
            float c = 0;
            for (int k = 0; k < 24; k++)
                c += d->sy[s][k] * v[k];
            if (fabsf(c) > fabsf(bn))
                bn = c, bk = s;
        }
        bc = bk >= 0 ? bn / (d->sy_norm[bk] * sqrtf(q)) : 0;
        float a = fabsf(bc);
        const bool cont = d->last_n == d->n - 1; /* the sample before was looked at too */
        const float before = cont ? d->last_r : -1;
        d->last_r = a;
        d->last_n = d->n;
        if (a > DMR_SYNC_MIN - 0.15f)
            d->fine = 8;
        if (a > DMR_SYNC_MIN && a > d->best) {
            d->pk_prev = before;
            d->pk_next = -1;
            /* level and offset by least squares, v = dc + L s: the syncs
             * have more of one sign than of the other */
            float l = bn / (d->sy_norm[bk] * d->sy_norm[bk]); /* signed: the polarity */
            float sm = d->sy_mean[bk];
            d->best = a;
            d->best_at = now;
            d->best_kind = bk;
            d->best_pol = l > 0 ? 1.0f : -1.0f;
            d->best_lev = fabsf(l);
            d->best_dc = mean - l * sm;
            (void)v;
            d->best_age = 0;
        } else if (d->best > 0) {
            if (now == d->best_at + 1)
                d->pk_next = a;
            if (++d->best_age > 3) {
                /* the peak is behind: this burst, then one every 30 ms */
                d->best_at += mf_peak(d->pk_prev, d->best, d->pk_next);
                d->syncs++;
                d->npend = 0;
                for (int m = 0; m < 13 && d->npend < DMR_PENDING; m++)
                    d->pend[d->npend++] = (struct dmr_pending){ .at = d->best_at + m * 144 * d->sps, .m = m,
                                                                .kind = d->best_kind, .pol = d->best_pol,
                                                                .lev = d->best_lev, .dc = d->best_dc };
                d->best = 0;
                d->holdoff = d->best_at + 10 * d->sps; /* the same peak, once */
            }
        }
    }
    /* bursts whose last symbol is in */
    for (int i = 0; i < d->npend;) {
        if (now >= d->pend[i].at + (131 - 77) * d->sps + 2) {
            struct dmr_pending p = d->pend[i];
            memmove(&d->pend[i], &d->pend[i + 1], sizeof(p) * (size_t)(d->npend - i - 1));
            d->npend--;
            dmr_burst_at(d, &p);
        } else
            i++;
    }
    if (d->n % 2500 == 0)
        dmr_quiet(d);
}

#endif
