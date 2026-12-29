/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * YSF (Yaesu System Fusion, C4FM) on the FM discriminator: signalling
 * only. The callsigns (source, destination, the repeater's downlink and
 * uplink), group or individual, the DG-ID. The voice is not decoded.
 *
 * - 4FSK at 4800 symbols/s, a frame every 100 ms: 40 bits of sync
 *   (0xD471C9634D), 200 bits of FICH, 720 bits of payload.
 * - FICH: interleaved (5 x 20 dibits), convolutional code K = 5 (taps
 *   1+D^3+D^4 and 1+D+D^2+D^4), 4 x Golay(24,12), 4 bytes and a CRC-CCITT:
 *   frame type (header, communication, terminator), call mode, frame
 *   number, data type (V/D mode 1 or 2, voice or data full rate), DG-ID.
 * - The callsigns: in the header and the terminator 20 bytes (destination,
 *   source) in the first 9 of each 18 payload bytes, interleaved 9 x 20,
 *   the same code, a CRC-CCITT, whitened, the downlink and uplink in the
 *   other 9. In V/D mode 1 the same per frame (frame 0: destination and
 *   source, 1: downlink and uplink), in V/D mode 2 10 bytes in 5 of each
 *   18 (frame 0 destination, 1 source, 2 downlink, 3 uplink).
 * The layouts follow MMDVMHost (G4KLX, GPL-2.0 or later), the test checks
 * against its encoders.
 */
#ifndef YSF_H
#define YSF_H

#include "dvfec.h"
#include "fsk4.h"

#define YSF_END_S 0.5

enum { YSF_EV_CALL, YSF_EV_RPT, YSF_EV_END };

struct ysf_ev {
    int type;
    char src[12], dst[12], down[12], up[12];
    bool group;          /* group (CQ or a group), else individual */
    int dgid;
    int dt;              /* 0 V/D mode 1, 1 data full rate, 2 V/D mode 2, 3 voice full rate */
};

typedef void (*ysf_cb)(void *user, const struct ysf_ev *e);

static const uint8_t ysf_white[20] = { 0x93, 0xD7, 0x51, 0x21, 0x9C, 0x2F, 0x6C, 0xD0, 0xEF, 0x0F,
                                       0xF8, 0x3D, 0xF1, 0x73, 0x20, 0x94, 0xED, 0x1E, 0x7C, 0xD8 };

struct ysf {
    ysf_cb cb;
    void *user;
    struct fsk4 f;
    bool pend;
    double p_at;
    float p_pol, p_lev, p_dc;
    /* the call */
    bool call, said, rpt_said;
    double last;
    char src[12], dst[12], down[12], up[12];
    bool group;
    int dgid, dt;
    unsigned frames, bad;
};

static inline void ysf_init(struct ysf *y, double fs, ysf_cb cb, void *user)
{
    static const uint8_t sync[5] = { 0xD4, 0x71, 0xC9, 0x63, 0x4D };
    memset(y, 0, sizeof(*y));
    y->cb = cb;
    y->user = user;
    fsk4_init(&y->f, fs, 4800, false, 0.90f);
    fsk4_matched(&y->f, MF_RRC);
    fsk4_pattern(&y->f, 0, sync, 20);
    y->f.npat = 1;
}

static inline void ysf_emit(struct ysf *y, int type)
{
    struct ysf_ev e = { .type = type, .group = y->group, .dgid = y->dgid, .dt = y->dt };
    memcpy(e.src, y->src, sizeof(e.src));
    memcpy(e.dst, y->dst, sizeof(e.dst));
    memcpy(e.down, y->down, sizeof(e.down));
    memcpy(e.up, y->up, sizeof(e.up));
    if (y->cb)
        y->cb(y->user, &e);
}

static inline void ysf_end(struct ysf *y)
{
    if (y->call && y->said)
        ysf_emit(y, YSF_EV_END);
    y->call = y->said = y->rpt_said = false;
    y->src[0] = y->dst[0] = y->down[0] = y->up[0] = '\0';
}

/* a data channel: nb bytes of each 18 from offset off of the payload,
 * interleaved nb x 20 dibits: its nout bytes after the CRC check, unwhitened */
static inline bool ysf_dch(const uint8_t *pay, int off, int nb, int nout, uint8_t *out)
{
    uint8_t ch[45 * 8], pairs[2 * 180], bits[180];
    int nbits = nb * 5 * 8, npairs = nbits / 2;
    for (int b = 0; b < 5; b++)
        memcpy(ch + nb * 8 * b, pay + 144 * b + off * 8, (size_t)(nb * 8));
    for (int i = 0; i < npairs; i++) {
        int n = (i % nb) * 40 + (i / nb) * 2;
        pairs[2 * i] = ch[n];
        pairs[2 * i + 1] = ch[n + 1];
    }
    if (dv_viterbi(pairs, npairs, 5, 0x19, 0x17, bits) < 0)
        return false;
    uint8_t by[23];
    dv_bytes(bits, nout + 2, by);
    if (!dv_crc16_ok(by, nout + 2))
        return false;
    for (int i = 0; i < nout; i++)
        out[i] = by[i] ^ ysf_white[i];
    return true;
}

static inline void ysf_set(char *to, const uint8_t *c)
{
    char s[12];
    dv_call(c, 10, s, sizeof(s));
    if (s[0])
        memcpy(to, s, sizeof(s));
}

/* the callsigns known: the call, then its repeater */
static inline void ysf_say(struct ysf *y)
{
    if (!y->said && y->src[0]) {
        y->said = true;
        ysf_emit(y, YSF_EV_CALL);
    }
    if (y->said && !y->rpt_said && (y->down[0] || y->up[0])) {
        y->rpt_said = true;
        ysf_emit(y, YSF_EV_RPT);
    }
}

/* one frame of 960 bits */
static inline void ysf_frame(struct ysf *y, const uint8_t *b)
{
    uint8_t pairs[200], bits[100], fich[6];
    for (int i = 0; i < 100; i++) {
        int n = (i % 5) * 40 + (i / 5) * 2;
        pairs[2 * i] = b[40 + n];
        pairs[2 * i + 1] = b[40 + n + 1];
    }
    dv_viterbi(pairs, 100, 5, 0x19, 0x17, bits);
    uint32_t g[4];
    for (int k = 0; k < 4; k++) {
        uint32_t w = 0;
        for (int i = 0; i < 24; i++)
            w = w << 1 | bits[24 * k + i];
        int d = dv_golay24_dec(w);
        if (d < 0) {
            y->bad++;
            return;
        }
        g[k] = (uint32_t)d;
    }
    fich[0] = (uint8_t)(g[0] >> 4), fich[1] = (uint8_t)(g[0] << 4 | g[1] >> 8), fich[2] = (uint8_t)g[1];
    fich[3] = (uint8_t)(g[2] >> 4), fich[4] = (uint8_t)(g[2] << 4 | g[3] >> 8), fich[5] = (uint8_t)g[3];
    if (!dv_crc16_ok(fich, 6)) {
        y->bad++;
        return;
    }
    y->frames++;
    int fi = fich[0] >> 6 & 3, cm = fich[0] >> 2 & 3, fn = fich[1] >> 3 & 7, dt = fich[2] & 3, dgid = fich[3] & 0x7F;
    const uint8_t *pay = b + 240;
    uint8_t c[20];
    if (fi == 0 && y->call) /* a new header: a new call */
        ysf_end(y);
    if (!y->call) {
        y->call = true;
        y->group = cm != 3;
        y->dgid = dgid;
        y->dt = dt;
    }
    y->last = (double)y->f.n / y->f.fs;
    if (fi == 0 || fi == 2) { /* header, terminator */
        if (ysf_dch(pay, 0, 9, 20, c))
            ysf_set(y->dst, c), ysf_set(y->src, c + 10);
        if (ysf_dch(pay, 9, 9, 20, c))
            ysf_set(y->down, c), ysf_set(y->up, c + 10);
        ysf_say(y);
        if (fi == 2)
            ysf_end(y);
        return;
    }
    if (fi != 1)
        return;
    if (dt == 0 && fn <= 1 && ysf_dch(pay, 0, 9, 20, c)) { /* V/D mode 1 */
        if (fn == 0)
            ysf_set(y->dst, c), ysf_set(y->src, c + 10);
        else
            ysf_set(y->down, c), ysf_set(y->up, c + 10);
    } else if (dt == 2 && fn <= 3 && ysf_dch(pay, 0, 5, 10, c)) { /* V/D mode 2 */
        ysf_set(fn == 0 ? y->dst : fn == 1 ? y->src : fn == 2 ? y->down : y->up, c);
    }
    ysf_say(y);
}

static inline void ysf_push(struct ysf *y, float x)
{
    if (fsk4_push(&y->f, x)) {
        y->pend = true;
        y->p_at = y->f.at, y->p_pol = y->f.pol, y->p_lev = y->f.lev, y->p_dc = y->f.dc;
    }
    if (y->pend && fsk4_now(&y->f) >= y->p_at + 460 * y->f.sps + 2) {
        uint8_t b[960];
        y->pend = false;
        fsk4_bits(&y->f, y->p_at, -19, 480, y->p_pol, y->p_lev, y->p_dc, b);
        ysf_frame(y, b);
    }
    if (y->f.n % 2500 == 0 && y->call && (double)y->f.n / y->f.fs - y->last > YSF_END_S)
        ysf_end(y);
}

#endif
