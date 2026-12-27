/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dvfec.h: the codes the digital voice modes share (YSF, NXDN, D-STAR,
 * dPMR), for their signalling: a Viterbi decoder for rate 1/2
 * convolutional codes up to K = 7, Golay(24,12) (Golay 23,12 with
 * generator 0xC75 and an overall parity bit, made from the polynomial),
 * CRC-CCITT, bits to bytes. Header only, no hardware.
 */
#ifndef DVFEC_H
#define DVFEC_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* the parity of v */
static inline int dv_par(uint32_t v)
{
    return __builtin_popcount(v) & 1;
}

/* rate 1/2, constraint length k, the two outputs from the taps g1 and g2
 * (bit 0 the newest input bit, bit i the one i bits before): n output
 * pairs in, n - (k - 1) data bits out (the encoder ended in state 0).
 * Hard decisions, 2 an erasure (a punctured bit). The number of output
 * bits it had to change */
static inline int dv_viterbi(const uint8_t *in, int n, int k, uint32_t g1, uint32_t g2, uint8_t *out)
{
    enum { MAXN = 400, MAXS = 64 };
    static uint8_t dec[MAXN][MAXS];
    int ns = 1 << (k - 1), m[MAXS], nm[MAXS];
    if (n > MAXN || ns > MAXS)
        return -1;
    for (int s = 0; s < ns; s++)
        m[s] = s ? 1 << 20 : 0;
    for (int t = 0; t < n; t++) {
        for (int s = 0; s < ns; s++)
            nm[s] = 1 << 30;
        for (int s = 0; s < ns; s++) {
            for (int b = 0; b < 2; b++) {
                uint32_t reg = (uint32_t)s << 1 | (uint32_t)b; /* the newest bit at the bottom */
                int o1 = dv_par(reg & g1), o2 = dv_par(reg & g2);
                int cost = m[s] + (in[2 * t] < 2 && o1 != in[2 * t]) + (in[2 * t + 1] < 2 && o2 != in[2 * t + 1]);
                int ns2 = (int)(reg & (uint32_t)(ns - 1));
                if (cost < nm[ns2]) {
                    nm[ns2] = cost;
                    dec[t][ns2] = (uint8_t)(s >> (k - 2)); /* the bit that left the register */
                }
            }
        }
        memcpy(m, nm, sizeof(int) * (size_t)ns);
    }
    /* back from state 0 (the tail bits) */
    int s = 0, cost = m[0];
    uint8_t bits[MAXN];
    for (int t = n - 1; t >= 0; t--) {
        bits[t] = (uint8_t)(s & 1);
        s = (s >> 1) | (dec[t][s] << (k - 2));
    }
    memcpy(out, bits, (size_t)(n - (k - 1)));
    return cost;
}

/* the encoder of the same code, for the tests */
static inline void dv_conv(const uint8_t *in, int n, int k, uint32_t g1, uint32_t g2, uint8_t *out)
{
    uint32_t reg = 0;
    for (int i = 0; i < n + k - 1; i++) {
        reg = (reg << 1 | (i < n ? in[i] : 0)) & ((1u << k) - 1);
        out[2 * i] = (uint8_t)dv_par(reg & g1);
        out[2 * i + 1] = (uint8_t)dv_par(reg & g2);
    }
}

static inline uint32_t dv_rem(uint32_t v, int deg, uint32_t g)
{
    for (int b = 31; b >= deg; b--)
        if (v >> b & 1)
            v ^= g << (b - deg);
    return v;
}

static inline uint32_t dv_golay24(uint32_t d)
{
    uint32_t w = (d << 11) | dv_rem(d << 11, 11, 0xC75);
    return (w << 1) | (uint32_t)dv_par(w);
}

/* the 12 data bits of a Golay(24,12) word, -1 if more than 3 bits are wrong */
static inline int dv_golay24_dec(uint32_t w)
{
    int best = -1, bd = 99;
    for (uint32_t d = 0; d < 4096; d++) {
        int e = __builtin_popcount(dv_golay24(d) ^ w);
        if (e < bd)
            bd = e, best = (int)d;
        if (!e)
            break;
    }
    return bd <= 3 ? best : -1;
}

/* CRC-CCITT, 0x1021 from 0, inverted, in the last two bytes */
static inline uint16_t dv_crc16(const uint8_t *d, int n)
{
    uint16_t c = 0;
    for (int i = 0; i < n; i++) {
        c ^= (uint16_t)(d[i] << 8);
        for (int b = 0; b < 8; b++)
            c = (uint16_t)(c & 0x8000 ? (c << 1) ^ 0x1021 : c << 1);
    }
    return (uint16_t)~c;
}

static inline bool dv_crc16_ok(const uint8_t *d, int n)
{
    uint16_t c = dv_crc16(d, n - 2);
    return d[n - 2] == (c >> 8) && d[n - 1] == (c & 0xFF);
}

static inline void dv_bytes(const uint8_t *bits, int nbytes, uint8_t *out)
{
    for (int i = 0; i < nbytes; i++) {
        out[i] = 0;
        for (int b = 0; b < 8; b++)
            out[i] = (uint8_t)(out[i] << 1 | bits[8 * i + b]);
    }
}

/* a callsign of n characters without its padding, "" if it is all spaces */
static inline void dv_call(const uint8_t *c, int n, char *out, int size)
{
    int k = 0;
    for (int i = 0; i < n && k < size - 1; i++)
        out[k++] = c[i] >= 32 && c[i] < 127 ? (char)c[i] : '?';
    while (k > 0 && out[k - 1] == ' ')
        k--;
    out[k] = '\0';
    for (int i = 0; i < k; i++)
        if (out[i] == ' ')
            out[i] = '_';
}

#endif
