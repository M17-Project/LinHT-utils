/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * NXDN (NXDN48: 4800 bit/s on 6.25 kHz) on the FM discriminator:
 * signalling only. Who calls whom (unit and group IDs), group or
 * individual, the RAN. The voice is not decoded.
 *
 * - 4FSK at 2400 symbols/s, a frame every 80 ms: 20 bits of frame sync
 *   (0xCDF59), then all of it scrambled with a fixed sequence.
 * - LICH: 8 bits (each followed by a filler bit), channel and steal
 *   fields, a parity bit.
 * - SACCH: 60 bits interleaved (12 x 5), punctured, convolutional K = 5
 *   (taps 1+D^3+D^4 and 1+D+D^2+D^4), 26 bits and a CRC-6: the structure,
 *   the RAN, 18 bits of the layer 3 message (four frames make one: the
 *   call of a voice superframe, for a late start).
 * - FACCH1: 144 bits (instead of voice) interleaved (16 x 9), punctured,
 *   the same code, 80 bits and a CRC-12: a layer 3 message (VCALL: the
 *   call, TX_REL: its end).
 * The layouts follow MMDVMHost (G4KLX, GPL-2.0 or later), the test checks
 * against its encoders.
 */
#ifndef NXDN_H
#define NXDN_H

#include "dvfec.h"
#include "fsk4.h"

#define NXDN_END_S 0.5

enum { NXDN_EV_CALL, NXDN_EV_END, NXDN_EV_DATA };

struct nxdn_ev {
    int type;
    int ran;
    bool group;
    unsigned src, dst;
};

typedef void (*nxdn_cb)(void *user, const struct nxdn_ev *e);

static const uint8_t nxdn_scr[48] = {
    0x00, 0x00, 0x00, 0x82, 0xA0, 0x88, 0x8A, 0x00, 0xA2, 0xA8, 0x82, 0x8A, 0x82, 0x02,
    0x20, 0x08, 0x8A, 0x20, 0xAA, 0xA2, 0x82, 0x08, 0x22, 0x8A, 0xAA, 0x08, 0x28, 0x88,
    0x28, 0x28, 0x00, 0x0A, 0x02, 0x82, 0x20, 0x28, 0x82, 0x2A, 0xAA, 0x20, 0x22, 0x80,
    0xA8, 0x8A, 0x08, 0xA0, 0xAA, 0x02 };

struct nxdn {
    nxdn_cb cb;
    void *user;
    struct fsk4 f;
    bool pend;
    double p_at;
    float p_pol, p_lev, p_dc;
    bool call;
    double last;
    unsigned src, dst;
    bool group;
    int ran;
    uint8_t l3[9];       /* the message of the SACCH parts so far */
    int parts;           /* bits: which parts are there */
    double lock;         /* no sync before this sample: inside a frame */
    unsigned frames, bad;
};

static inline void nxdn_init(struct nxdn *x, double fs, nxdn_cb cb, void *user)
{
    static const uint8_t fsw[3] = { 0xCD, 0xF5, 0x90 };
    memset(x, 0, sizeof(*x));
    x->cb = cb;
    x->user = user;
    fsk4_init(&x->f, fs, 2400, false, 0.90f);
    fsk4_matched(&x->f, MF_RRC_ISINC);
    fsk4_pattern(&x->f, 0, fsw, 10);
    x->f.npat = 1;
}

static inline void nxdn_emit(struct nxdn *x, int type, bool group, unsigned src, unsigned dst)
{
    struct nxdn_ev e = { .type = type, .ran = x->ran, .group = group, .src = src, .dst = dst };
    if (x->cb)
        x->cb(x->user, &e);
}

static inline void nxdn_end(struct nxdn *x)
{
    if (x->call)
        nxdn_emit(x, NXDN_EV_END, x->group, x->src, x->dst);
    x->call = false;
    x->parts = 0;
}

/* a layer 3 message */
static inline void nxdn_l3(struct nxdn *x, const uint8_t *m)
{
    int type = m[0] & 0x3F;
    bool group = !(m[2] & 0x80);
    unsigned src = (unsigned)m[3] << 8 | m[4], dst = (unsigned)m[5] << 8 | m[6];
    if (type == 0x01) { /* VCALL */
        if (x->call && x->src == src && x->dst == dst && x->group == group)
            return;
        if (x->call)
            nxdn_end(x);
        x->call = true, x->src = src, x->dst = dst, x->group = group;
        x->last = (double)x->f.n / x->f.fs;
        nxdn_emit(x, NXDN_EV_CALL, group, src, dst);
    } else if (type == 0x08) { /* TX_REL */
        if (!x->call) /* the end heard only: the call first */
            nxdn_l3(x, (const uint8_t[]){ 0x01, m[1], m[2], m[3], m[4], m[5], m[6], 0, 0 });
        nxdn_end(x);
    } else if (type == 0x09) { /* DCALL_HDR */
        nxdn_emit(x, NXDN_EV_DATA, group, src, dst);
    }
}

/* n coded bits from off, interleaved cols x rows, punctured where punc says
 * (every pstep-th from pfirst, pn of them): the decoded bits */
static inline void nxdn_deconv(const uint8_t *b, int off, int n, int cols, int pfirst, int pstep, int pn, int nout,
                               uint8_t *out)
{
    uint8_t t1[144], t2[210];
    int rows = n / cols;
    for (int i = 0; i < n; i++)
        t1[i] = b[off + (i % cols) * rows + i / cols];
    int k = 0, idx = 0;
    for (int i = 0; i < n; i++) {
        if (idx < pn && k == pfirst + idx * pstep) {
            t2[k++] = 2; /* punctured: an erasure */
            idx++;
        }
        t2[k++] = t1[i];
    }
    for (int i = 0; i < 8; i++)
        t2[k++] = 0;
    dv_viterbi(t2, k / 2, 5, 0x19, 0x17, out);
    (void)nout;
}

static inline bool nxdn_crc(const uint8_t *bits, int n, int width, uint32_t poly)
{
    uint32_t c = (1u << width) - 1, top = 1u << (width - 1);
    for (int i = 0; i < n; i++) {
        bool b = bits[i] ^ ((c & top) != 0);
        c = (c << 1) & ((1u << width) - 1);
        if (b)
            c ^= poly;
    }
    for (int i = 0; i < width; i++)
        if (bits[n + i] != (c >> (width - 1 - i) & 1))
            return false;
    return true;
}

/* one frame of 384 bits (as received, scrambled) */
static inline void nxdn_frame(struct nxdn *x, const uint8_t *rx)
{
    uint8_t b[384];
    for (int i = 0; i < 384; i++)
        b[i] = rx[i] ^ (nxdn_scr[i / 8] >> (7 - i % 8) & 1);
    int lich = 0;
    for (int i = 0; i < 8; i++)
        lich = lich << 1 | b[20 + 2 * i];
    bool par = (lich & 0xF0) == 0x80 || (lich & 0xF0) == 0xB0;
    if (par != (lich & 1)) {
        x->bad++;
        return;
    }
    x->frames++;
    int steal = lich >> 2 & 3;
    if (x->call)
        x->last = (double)x->f.n / x->f.fs;

    /* SACCH: the RAN, a part of the message */
    uint8_t s[40];
    nxdn_deconv(b, 36, 60, 12, 5, 6, 12, 36, s);
    if (nxdn_crc(s, 26, 6, 0x27)) {
        int sr = s[0] << 1 | s[1], ran = 0;
        for (int i = 2; i < 8; i++)
            ran = ran << 1 | s[i];
        x->ran = ran;
        int part = 3 - sr; /* 1/4 first (structure 3), then 2/4, 3/4, 4/4 */
        if (steal == 3) { /* voice frames: a superframe's message */
            if (part == 0)
                memset(x->l3, 0, sizeof(x->l3)), x->parts = 0;
            for (int i = 0; i < 18; i++)
                if (s[8 + i])
                    x->l3[(part * 18 + i) / 8] |= (uint8_t)(0x80 >> ((part * 18 + i) % 8));
            x->parts |= 1 << part;
            if (x->parts == 15) {
                x->parts = 0;
                nxdn_l3(x, x->l3);
            }
        }
    }
    /* FACCH1 in one or both halves */
    for (int h = 0; h < 2; h++) {
        if (!(steal == 0 || (steal == 1 && h == 0) || (steal == 2 && h == 1)))
            continue;
        uint8_t m[100], l3[10];
        nxdn_deconv(b, 96 + 144 * h, 144, 16, 1, 4, 48, 96, m);
        if (!nxdn_crc(m, 80, 12, 0x80F))
            continue;
        dv_bytes(m, 10, l3);
        nxdn_l3(x, l3);
        break; /* both halves carry the same */
    }
}

static inline void nxdn_push(struct nxdn *x, float v)
{
    /* a 10-symbol sync turns up in a frame now and then: inside a frame
     * (the next sync 192 symbols on) none is taken */
    if (fsk4_push(&x->f, v) && x->f.at >= x->lock) {
        x->pend = true;
        x->p_at = x->f.at, x->p_pol = x->f.pol, x->p_lev = x->f.lev, x->p_dc = x->f.dc;
        x->lock = x->f.at + 186 * x->f.sps;
    }
    if (x->pend && fsk4_now(&x->f) >= x->p_at + 182 * x->f.sps + 2) {
        uint8_t b[384];
        x->pend = false;
        fsk4_bits(&x->f, x->p_at, -9, 192, x->p_pol, x->p_lev, x->p_dc, b);
        nxdn_frame(x, b);
    }
    if (x->f.n % 2500 == 0 && x->call && (double)x->f.n / x->f.fs - x->last > NXDN_END_S)
        nxdn_end(x);
}

#endif
