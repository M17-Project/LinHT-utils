/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Vaisala RS41 frames, see rs41.h */
#include "rs41.h"

#include <math.h>
#include <string.h>

const uint8_t rs41_sync[RS41_SYNC_LEN] = { 0x10, 0xB6, 0xCA, 0x11, 0x22, 0x96, 0x12, 0xF8 };

static const uint8_t mask[64] = {
    0x96, 0x83, 0x3E, 0x51, 0xB1, 0x49, 0x08, 0x98, 0x32, 0x05, 0x59, 0x0E, 0xF9, 0x44, 0xC6, 0x26,
    0x21, 0x60, 0xC2, 0xEA, 0x79, 0x5D, 0x6D, 0xA1, 0x54, 0x69, 0x47, 0x0C, 0xDC, 0xE8, 0x5C, 0xF1,
    0xF7, 0x76, 0x82, 0x7F, 0x07, 0x99, 0xA2, 0x2C, 0x93, 0x7C, 0x30, 0x63, 0xF5, 0x10, 0x2E, 0x61,
    0xD0, 0xBC, 0xB4, 0xB6, 0x06, 0xAA, 0xF4, 0x23, 0x78, 0x6E, 0x3B, 0xAE, 0xBF, 0x7B, 0x4C, 0xC1,
};

void rs41_scramble(uint8_t *frame, int len)
{
    for (int i = 0; i < len; i++)
        frame[i] ^= mask[i % 64];
}

int rs41_frame_len(const uint8_t *frame)
{
    /* the type byte, by majority of its nibbles' bits as damaged ones occur */
    int ft = 0;
    for (int i = 0; i < 4; i++)
        ft += ((frame[0x38] >> i) & 1) - ((frame[0x38] >> (i + 4)) & 1);
    return ft > 0 ? RS41_STD_LEN : ft < 0 ? RS41_EXT_LEN : 0;
}

/* ---- Reed-Solomon RS(255,231), GF(256) 0x11D, alpha = 2, roots alpha^0..23 ---- */

#define RS_N 255
#define RS_R 24
#define RS_K (RS_N - RS_R)
#define PAR_POS 8  /* frame position of the 48 parity bytes */
#define MSG_POS 56 /* of the message bytes, the codewords alternate */

static uint8_t gexp[512], glog[256], gen[RS_R + 1];
static bool tables;

static uint8_t gmul(uint8_t a, uint8_t b)
{
    return a && b ? gexp[glog[a] + glog[b]] : 0;
}

static uint8_t ginv(uint8_t a)
{
    return gexp[255 - glog[a]];
}

static void rs_tables(void)
{
    unsigned x = 1;

    if (tables)
        return;
    for (int i = 0; i < 255; i++) {
        gexp[i] = gexp[i + 255] = (uint8_t)x;
        glog[x] = (uint8_t)i;
        x <<= 1;
        if (x & 0x100)
            x ^= 0x11D;
    }
    gexp[510] = gexp[0];
    /* g(x) = (x - a^0)(x - a^1)...(x - a^23), gen[i] the coefficient of x^i */
    memset(gen, 0, sizeof(gen));
    gen[0] = 1;
    for (int j = 0; j < RS_R; j++) {
        for (int i = j + 1; i > 0; i--)
            gen[i] = gen[i - 1] ^ gmul(gen[i], gexp[j]);
        gen[0] = gmul(gen[0], gexp[j]);
    }
    tables = true;
}

/* c[i] is the coefficient of x^i: c[0..23] parity, c[24..254] the message */
static void rs_parity(uint8_t c[RS_N])
{
    uint8_t r[RS_N];

    memcpy(r, c, RS_N);
    memset(r, 0, RS_R);
    for (int d = RS_N - 1; d >= RS_R; d--) {
        uint8_t q = r[d];
        if (q)
            for (int j = 0; j <= RS_R; j++)
                r[d - RS_R + j] ^= gmul(q, gen[j]);
    }
    memcpy(c, r, RS_R); /* r[24..] is zero now */
}

/* errors corrected, -1 too many; usable: highest position that can carry
 * data (the rest is zero padding, an error there means a wrong decoding) */
static int rs_decode(uint8_t c[RS_N], int usable)
{
    uint8_t s[RS_R], lam[RS_R + 1] = { 1 }, b[RS_R + 1] = { 1 }, t[RS_R + 1], om[RS_R];
    int l = 0, m = 1, nerr = 0, pos[RS_R / 2];
    uint8_t bb = 1;
    bool any = false;

    for (int j = 0; j < RS_R; j++) { /* syndromes S_j = c(a^j) */
        uint8_t v = 0;
        for (int i = RS_N - 1; i >= 0; i--)
            v = gmul(v, gexp[j]) ^ c[i];
        s[j] = v;
        any |= v != 0;
    }
    if (!any)
        return 0;
    for (int n = 0; n < RS_R; n++) { /* Berlekamp-Massey */
        uint8_t d = s[n];
        for (int i = 1; i <= l; i++)
            d ^= gmul(lam[i], s[n - i]);
        if (!d) {
            m++;
            continue;
        }
        memcpy(t, lam, sizeof(t));
        uint8_t coef = gmul(d, ginv(bb));
        for (int i = 0; i + m <= RS_R; i++)
            lam[i + m] ^= gmul(coef, b[i]);
        if (2 * l <= n) {
            l = n + 1 - l;
            memcpy(b, t, sizeof(b));
            bb = d;
            m = 1;
        } else {
            m++;
        }
    }
    if (l > RS_R / 2)
        return -1;
    for (int i = 0; i < RS_N; i++) { /* Chien: Lambda(a^-i) == 0, error at i */
        uint8_t v = 0;
        for (int k = l; k >= 0; k--)
            v = gmul(v, gexp[(255 - i) % 255]) ^ lam[k];
        if (!v) {
            if (nerr == RS_R / 2)
                return -1;
            pos[nerr++] = i;
        }
    }
    if (nerr != l)
        return -1;
    for (int k = 0; k < RS_R; k++) { /* Omega = S Lambda mod x^24 */
        uint8_t v = 0;
        for (int i = 0; i <= k && i <= l; i++)
            v ^= gmul(lam[i], s[k - i]);
        om[k] = v;
    }
    for (int e = 0; e < nerr; e++) { /* Forney, b = 0: e = X Omega(1/X) / Lambda'(1/X) */
        uint8_t xi = gexp[(255 - pos[e]) % 255], num = 0, den = 0, p = 1;
        if (pos[e] > usable)
            return -1;
        for (int k = 0; k < RS_R; k++) {
            num ^= gmul(om[k], p);
            p = gmul(p, xi);
        }
        p = 1;
        for (int k = 1; k <= l; k += 2) { /* odd terms of Lambda: its derivative */
            den ^= gmul(lam[k], p);
            p = gmul(p, gmul(xi, xi));
        }
        if (!den)
            return -1;
        c[pos[e]] ^= gmul(gexp[pos[e]], gmul(num, ginv(den)));
    }
    return nerr;
}

static void to_cw(const uint8_t *f, int len, int w, uint8_t c[RS_N])
{
    for (int i = 0; i < RS_R; i++)
        c[i] = f[PAR_POS + w * RS_R + i];
    for (int k = 0; k < RS_K; k++) {
        int p = MSG_POS + 2 * k + w;
        c[RS_R + k] = p < len ? f[p] : 0;
    }
}

static void from_cw(uint8_t *f, int len, int w, const uint8_t c[RS_N])
{
    for (int i = 0; i < RS_R; i++)
        f[PAR_POS + w * RS_R + i] = c[i];
    for (int k = 0; k < RS_K; k++) {
        int p = MSG_POS + 2 * k + w;
        if (p < len)
            f[p] = c[RS_R + k];
    }
}

int rs41_correct(uint8_t *frame, int len)
{
    uint8_t c[2][RS_N];
    int fixed = 0;

    rs_tables();
    for (int w = 0; w < 2; w++) {
        /* the last message position of this codeword inside the frame */
        int usable = RS_R + (len - MSG_POS - w + 1) / 2 - 1, n;
        to_cw(frame, len, w, c[w]);
        if ((n = rs_decode(c[w], usable)) < 0)
            return -1;
        fixed += n;
    }
    for (int w = 0; w < 2; w++)
        from_cw(frame, len, w, c[w]);
    return fixed;
}

void rs41_encode(uint8_t *frame, int len)
{
    uint8_t c[RS_N];

    rs_tables();
    for (int w = 0; w < 2; w++) {
        to_cw(frame, len, w, c);
        rs_parity(c);
        from_cw(frame, len, w, c);
    }
}

uint16_t rs41_crc(const uint8_t *data, int len)
{
    uint16_t r = 0xFFFF;

    for (int i = 0; i < len; i++) {
        r ^= (uint16_t)(data[i] << 8);
        for (int j = 0; j < 8; j++)
            r = (r & 0x8000) ? (uint16_t)((r << 1) ^ 0x1021) : (uint16_t)(r << 1);
    }
    return r;
}

/* ---- blocks ---- */

static int32_t i32(const uint8_t *p)
{
    return (int32_t)((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24);
}

static int16_t i16(const uint8_t *p)
{
    return (int16_t)(p[0] | p[1] << 8);
}

static void gps_pos(const uint8_t *d, struct rs41_info *o)
{
    /* ECEF in cm and cm/s to WGS84, Bowring's formula */
    const double a = 6378137.0, f = 1 / 298.257223563, b = a * (1 - f);
    const double e2 = f * (2 - f), ep2 = (a * a - b * b) / (b * b);
    double x = i32(d) / 100.0, y = i32(d + 4) / 100.0, z = i32(d + 8) / 100.0;
    double p = sqrt(x * x + y * y), th = atan2(z * a, p * b);
    double lat = atan2(z + ep2 * b * pow(sin(th), 3), p - e2 * a * pow(cos(th), 3));
    double lon = atan2(y, x), n = a / sqrt(1 - e2 * sin(lat) * sin(lat));
    double vx = i16(d + 12) / 100.0, vy = i16(d + 14) / 100.0, vz = i16(d + 16) / 100.0;
    double sl = sin(lat), cl = cos(lat), so = sin(lon), co = cos(lon);

    o->lat = lat * 180 / M_PI;
    o->lon = lon * 180 / M_PI;
    o->alt = p / cl - n;
    o->ve = (float)(-so * vx + co * vy);
    o->vn = (float)(-sl * co * vx - sl * so * vy + cl * vz);
    o->vu = (float)(cl * co * vx + cl * so * vy + sl * vz);
    o->sats = d[18];
    /* (0,0,0) or nonsense: no fix yet */
    o->pos = p > 1e6 && o->alt > -1000 && o->alt < 80000;
}

void rs41_parse(const uint8_t *f, int len, struct rs41_info *o)
{
    int fixed = o->fixed;

    memset(o, 0, sizeof(*o));
    o->fixed = fixed;
    for (int p = 0x39; p + 2 <= len;) {
        int id = f[p], l = f[p + 1];
        const uint8_t *d = f + p + 2;
        if (p + 4 + l > len)
            break;
        if (rs41_crc(d, l) == (uint16_t)(d[l] | d[l + 1] << 8)) {
            if (id == 0x79 && l >= 13) {
                o->status = true;
                o->frame = (uint16_t)(d[0] | d[1] << 8);
                memcpy(o->serial, d + 2, 8);
                o->serial[8] = '\0';
                o->batt_v = d[10] / 10.0f;
            } else if (id == 0x7B && l >= 19) {
                gps_pos(d, o);
            } else if (id == 0x7C && l >= 6) {
                o->time = true;
                o->gps_week = (uint16_t)(d[0] | d[1] << 8);
                o->gps_tow_ms = (uint32_t)i32(d + 2);
            } else if (id == 0x7A) {
                o->ptu = true;
            } else if (id == 0x80) {
                o->encrypted = true;
            }
        }
        p += 4 + l;
    }
}
