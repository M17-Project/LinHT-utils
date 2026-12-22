/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * pocsag.h: a POCSAG receiver (ITU-R M.584) for the discriminator of
 * linht-analog, as DAPNET uses it (1200 bit/s on 439.9875 MHz in most of
 * Europe). Header only, so that its test builds without the radio.
 *
 * In: the FM discriminator at a fixed rate (25 kS/s in linht-analog), in
 * units of the peak deviation. A decoder for each of 512, 1200 and 2400
 * bit/s runs on it, each with both polarities (a 1 is the lower frequency in
 * the standard, some transmitters are the other way round).
 *
 * Bits: the carrier offset taken out (a mean of about 100 ms: a 2 kHz offset
 * moved the zero line by 40 % of the deviation, the crossings with it, and
 * no page came through, B210 2026-12-22), a moving average over a whole bit
 * (the matched filter of NRZ), a clock that moves 1/8 of the way to each
 * zero crossing, the bit taken half a bit after a crossing. Chosen on the same
 * I/Q signals against the half bit without the offset taken out: about 2 dB
 * more sensitive (19 instead of 1 of 20 pages at 1 dB carrier to noise in 16
 * kHz), 17 instead of 10 of 20 in 10 Hz fading; 30 ms followed the noise
 * spikes of the fades (materials/rftest/pocbench). A batch is the
 * sync word 0x7CD215D8 and 16 codewords (8 frames of 2), at most 2 bit
 * errors in the sync word. A codeword is 31 bits of BCH(31,21) (generator
 * 0x769) and an even parity bit: 2 errors corrected, 3 seen. In noise the
 * sync word turns up by chance every few minutes, and a quarter of random
 * codewords look correctable: a page is handed on when its own codewords are
 * all right and its batch has at least 8 of 16 (noise gives about 4), so a
 * fade or a gap elsewhere in the batch does not take it along. A page ends
 * with an idle codeword or the next address (transmitters fill the last batch
 * with idle codewords): one that only stops with the transmission was read
 * from noise or is cut, and is dropped, as is an alphanumeric page without
 * text. In the last batch (no sync word after it) only pages that ended
 * before its first broken codeword count: after the end of the signal the
 * rest of the batch is noise, and a quarter of noise looks like codewords.
 * An address
 * codeword (first bit 0) has 18 address bits, the frame gives the 3 low
 * bits of the RIC, and 2 function bits. The message codewords (first bit 1)
 * that follow carry 20 bits each: 7-bit characters (LSB first) for
 * alphanumeric pages, 4-bit BCD digits for numeric ones (function 0). The
 * page ends with the next address, an idle codeword or the end of the
 * batches.
 *
 * Text: 7-bit ASCII with the German variant of DAPNET (Ae Oe Ue at
 * 0x5B-0x5D, ae oe ue sz at 0x7B-0x7E), as UTF-8, control characters out,
 * line breaks as spaces (a page is one line on stdout).
 */
#ifndef POCSAG_H
#define POCSAG_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define POCSAG_SYNC 0x7CD215D8u
#define POCSAG_IDLE 0x7A89C197u
#define POCSAG_BCH_GEN 0x769u /* x^10 + x^9 + x^8 + x^6 + x^5 + x^3 + 1 */
#define POCSAG_MAX_CW 80      /* message codewords of one page: 228 characters */
#define POCSAG_TEXT 1024      /* UTF-8 bytes of a page */
#ifndef POCSAG_AVG            /* the average over this part of a bit */
#define POCSAG_AVG 1.0
#endif
#ifndef POCSAG_DC_S           /* the carrier offset over this many seconds, 0: not taken out */
#define POCSAG_DC_S 0.1
#endif

/* a page as it is handed on */
struct pocsag_page {
    uint32_t ric;
    int func;     /* 0..3 (A..D) */
    int baud;
    int errors;   /* bits corrected */
    bool damaged; /* a codeword that could not be corrected */
    char text[POCSAG_TEXT];
};

typedef void (*pocsag_cb)(void *user, const struct pocsag_page *p);

/* the remainder of the 31 bits (data in bits 30..0) divided by the generator */
static inline uint32_t pocsag_bch_rem(uint32_t cw31)
{
    for (int i = 30; i >= 10; i--)
        if (cw31 & (1u << i))
            cw31 ^= POCSAG_BCH_GEN << (i - 10);
    return cw31 & 0x3FF;
}

/* the 32-bit codeword of 21 data bits: BCH check bits and even parity */
static inline uint32_t pocsag_encode_cw(uint32_t data21)
{
    uint32_t cw = (data21 & 0x1FFFFF) << 10;
    cw |= pocsag_bch_rem(cw);
    cw <<= 1;
    return cw | (uint32_t)(__builtin_popcount(cw) & 1);
}

/* the codeword corrected in place: the bits changed (0 to 2), -1 if it cannot
 * be. The 32 bits (BCH(31,21) and even parity) have a distance of 6: 2 errors
 * are corrected and 3 are seen. 2 BCH corrections with a wrong parity are 3
 * errors: with them taken as 2, a word was "repaired" into another one (a page
 * with a wrong character marked ok, B210 at -105 dBm, 2026-12-22). */
static inline int pocsag_correct(uint32_t *cw)
{
    uint32_t c = *cw >> 1;
    int k = 0;

    if (pocsag_bch_rem(c)) {
        for (int i = 0; i < 31 && !k; i++)
            if (!pocsag_bch_rem(c ^ (1u << i))) {
                c ^= 1u << i;
                k = 1;
            }
        for (int i = 0; i < 31 && !k; i++)
            for (int j = i + 1; j < 31 && !k; j++)
                if (!pocsag_bch_rem(c ^ (1u << i) ^ (1u << j))) {
                    c ^= (1u << i) | (1u << j);
                    k = 2;
                }
        if (!k)
            return -1;
    }
    uint32_t out = c << 1;
    out |= (uint32_t)(__builtin_popcount(out) & 1);
    const int parity_wrong = (int)((out ^ *cw) & 1);
    if (k + parity_wrong > 2 || out == 0)
        return -1; /* 0 is a codeword too, but what an unmodulated carrier gives */
    *cw = out;
    return k + parity_wrong;
}

/* one character of the German 7-bit variant as UTF-8 */
static inline int pocsag_char(char *o, unsigned c)
{
    static const char *const de[] = { "\u00c4", "\u00d6", "\u00dc" };      /* 0x5B-0x5D */
    static const char *const de2[] = { "\u00e4", "\u00f6", "\u00fc", "\u00df" }; /* 0x7B-0x7E */
    const char *s = NULL;

    if (c >= 0x5B && c <= 0x5D)
        s = de[c - 0x5B];
    else if (c >= 0x7B && c <= 0x7E)
        s = de2[c - 0x7B];
    if (s) {
        size_t n = strlen(s);
        memcpy(o, s, n);
        return (int)n;
    }
    if (c == '\n' || c == '\r') {
        *o = ' ';
        return 1;
    }
    if (c < 0x20 || c == 0x7F)
        return 0;
    *o = (char)c;
    return 1;
}

/* the text of the message bits (20 per codeword, in the order sent) */
static inline void pocsag_text(struct pocsag_page *p, const uint32_t *msg, int n)
{
    int o = 0;

    p->text[0] = '\0';
    if (p->func == 0) { /* numeric: 4-bit BCD, LSB first */
        static const char digit[] = "0123456789*U -)(";
        for (int k = 0; k < n; k++)
            for (int d = 0; d < 5; d++) {
                unsigned v = (msg[k] >> (16 - 4 * d)) & 0xF, r = 0;
                for (int b = 0; b < 4; b++)
                    r |= ((v >> (3 - b)) & 1u) << b;
                if (o < POCSAG_TEXT - 1)
                    p->text[o++] = digit[r];
            }
        while (o > 0 && p->text[o - 1] == ' ') /* the padding */
            o--;
        p->text[o] = '\0';
        return;
    }
    unsigned c = 0, nb = 0;
    for (int k = 0; k < n; k++)
        for (int b = 19; b >= 0; b--) {
            c |= ((msg[k] >> b) & 1u) << nb;
            if (++nb == 7) {
                if (c && c != 0x03 && c != 0x04 && o < POCSAG_TEXT - 5) /* NUL, ETX, EOT: the end */
                    o += pocsag_char(p->text + o, c);
                c = 0;
                nb = 0;
            }
        }
    while (o > 0 && p->text[o - 1] == ' ')
        o--;
    p->text[o] = '\0';
}

/* one polarity at one bit rate */
struct pocsag_dec {
    int baud;
    bool invert;
    uint32_t sr;   /* the last 32 bits */
    int state;     /* 0 searching, 1 in a batch */
    int cw_bits;   /* bits of the codeword being read */
    int cw_index;  /* 0..15 in the batch */
    int bad_cw;    /* codewords of this batch that could not be corrected */
    int bad_first; /* the index of the first of them, 16 none */
    int done_at[8]; /* where each page of done[] ended */
    /* pages that ended in this batch, handed on when it proves good */
    struct pocsag_page done[8]; /* up to one per frame */
    int ndone;
    /* the page being received */
    bool in_page;
    struct pocsag_page page;
    uint32_t msg[POCSAG_MAX_CW];
    int nmsg;
    pocsag_cb cb;
    void *user;
};

/* the bit and clock part, shared by the two polarities */
struct pocsag_clk {
    int baud;
    double fs, phase, step;
    float avg[64];    /* a whole bit: 49 samples at 512 bit/s and 25 kS/s */
    int avg_n, avg_i;
    float sum, last;
    struct pocsag_dec dec[2];
};

struct pocsag {
    struct pocsag_clk clk[3];
    float dc, dc_a; /* the carrier offset, and its step per sample */
};

/* the page received so far is complete: it waits for the end of its batch */
static inline void pocsag_page_end(struct pocsag_dec *d)
{
    if (!d->in_page)
        return;
    d->in_page = false;
    pocsag_text(&d->page, d->msg, d->nmsg);
    if (d->page.func == 3 && !d->page.text[0])
        return; /* a stray address: no alphanumeric page is empty */
    if (d->ndone < 8) {
        d->done_at[d->ndone] = d->cw_index;
        d->done[d->ndone++] = d->page;
    }
}

/* the end of a batch: its pages handed on if it was good, else dropped with
 * the page that runs on (it began in garbage or in noise) */
static inline void pocsag_batch_end(struct pocsag_dec *d, bool last)
{
    bool good = d->bad_cw <= 8;

    for (int i = 0; good && i < d->ndone; i++)
        if (d->cb && !d->done[i].damaged && (!last || d->done_at[i] <= d->bad_first))
            d->cb(d->user, &d->done[i]);
    d->ndone = 0;
    d->bad_cw = 0;
    d->bad_first = 16;
    if (!good)
        d->in_page = false;
}

static inline void pocsag_codeword(struct pocsag_dec *d, uint32_t cw)
{
    int e = pocsag_correct(&cw);

    if (e < 0) {
        if (!d->bad_cw++)
            d->bad_first = d->cw_index;
        if (d->in_page)
            d->page.damaged = true;
        return; /* its place in the page stays empty */
    }
    if (cw == POCSAG_IDLE) {
        pocsag_page_end(d);
        return;
    }
    if (!(cw & 0x80000000u)) { /* an address */
        pocsag_page_end(d);
        d->in_page = true;
        d->nmsg = 0;
        memset(&d->page, 0, sizeof(d->page));
        d->page.ric = (((cw >> 13) & 0x3FFFF) << 3) | (uint32_t)(d->cw_index / 2);
        d->page.func = (int)((cw >> 11) & 3);
        d->page.baud = d->baud;
        d->page.errors = e;
        return;
    }
    if (d->in_page && d->nmsg < POCSAG_MAX_CW) {
        d->msg[d->nmsg++] = (cw >> 11) & 0xFFFFF;
        d->page.errors += e;
    }
}

static inline void pocsag_bit(struct pocsag_dec *d, int bit)
{
    d->sr = (d->sr << 1) | (uint32_t)bit;
    if (d->state == 0) {
        if (__builtin_popcount(d->sr ^ POCSAG_SYNC) <= 2) {
            d->state = 1;
            d->cw_bits = 0;
            d->cw_index = 0;
            d->bad_cw = 0;
            d->bad_first = 16;
            d->ndone = 0;
        }
        return;
    }
    if (++d->cw_bits < 32)
        return;
    d->cw_bits = 0;
    if (d->cw_index == 16) { /* where the next sync word belongs */
        if (__builtin_popcount(d->sr ^ POCSAG_SYNC) <= 2) {
            pocsag_batch_end(d, false);
            d->cw_index = 0;
        } else { /* the transmission is over: a page still open was cut */
            d->in_page = false;
            pocsag_batch_end(d, true);
            d->state = 0;
        }
        return;
    }
    pocsag_codeword(d, d->sr);
    d->cw_index++;
}

static inline void pocsag_init(struct pocsag *p, double fs, pocsag_cb cb, void *user)
{
    static const int bauds[3] = { 512, 1200, 2400 };

    memset(p, 0, sizeof(*p));
    p->dc_a = POCSAG_DC_S > 0 ? (float)(1.0 / (POCSAG_DC_S * fs)) : 0;
    for (int i = 0; i < 3; i++) {
        struct pocsag_clk *c = &p->clk[i];
        c->baud = bauds[i];
        c->fs = fs;
        c->step = bauds[i] / fs;
        c->avg_n = (int)(POCSAG_AVG * fs / bauds[i] + 0.5);
        if (c->avg_n < 1)
            c->avg_n = 1;
        if (c->avg_n > 64)
            c->avg_n = 64;
        for (int k = 0; k < 2; k++) {
            c->dec[k].baud = bauds[i];
            c->dec[k].invert = k == 1;
            c->dec[k].cb = cb;
            c->dec[k].user = user;
        }
    }
}

/* one discriminator sample */
static inline void pocsag_push(struct pocsag *p, float f)
{
    p->dc += p->dc_a * (f - p->dc);
    f -= p->dc;
    for (int i = 0; i < 3; i++) {
        struct pocsag_clk *c = &p->clk[i];
        c->sum += f - c->avg[c->avg_i];
        c->avg[c->avg_i] = f;
        c->avg_i = (c->avg_i + 1) % c->avg_n;
        float v = c->sum;
        /* a zero crossing is where a bit begins: phase 0. Pull the clock
         * 1/8 of the way there */
        if ((v >= 0) != (c->last >= 0)) {
            double e = c->phase < 0.5 ? -c->phase : 1 - c->phase;
            c->phase += e / 8;
        }
        c->last = v;
        double was = c->phase;
        c->phase += c->step;
        if (c->phase >= 1)
            c->phase -= 1;
        /* averaged over a bit, the crossings fall in the middle of the bits
         * and the sum is largest at their ends: half a bit after a crossing */
        if (was < 0.5 && c->phase >= 0.5) {
            int b = v < 0; /* a 1 is the lower frequency */
            pocsag_bit(&c->dec[0], b);
            pocsag_bit(&c->dec[1], !b);
        }
    }
}

/* the end of the signal: pages still open are handed on */
static inline void pocsag_flush(struct pocsag *p)
{
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 2; k++) {
            struct pocsag_dec *d = &p->clk[i].dec[k];
            if (d->state) { /* a batch cut short: the pages that ended in it */
                d->in_page = false;
                pocsag_batch_end(d, true);
            }
            d->state = 0;
        }
}

#endif
