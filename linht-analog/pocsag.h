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
 * Bits: a moving average over half a bit, a clock that moves 1/8 of the
 * way to each zero crossing, the bit taken in the middle. A batch is the
 * sync word 0x7CD215D8 and 16 codewords (8 frames of 2), at most 2 bit
 * errors in the sync word. A codeword is 31 bits of BCH(31,21) (generator
 * 0x769, up to 2 errors corrected) and an even parity bit. In noise the
 * sync word turns up by chance every few minutes, and a quarter of random
 * codewords look correctable: pages are handed on only from batches with
 * at least 14 of 16 codewords correctable. An address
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

/* the codeword corrected in place: the bits changed, -1 if the BCH part has
 * more than 2 errors. The parity bit is made right, not checked: after up
 * to 2 corrections it adds nothing that the batch check does not. */
static inline int pocsag_correct(uint32_t *cw)
{
    uint32_t c = *cw >> 1;

    if (pocsag_bch_rem(c)) {
        bool ok = false;
        for (int i = 0; i < 31 && !ok; i++)
            if (!pocsag_bch_rem(c ^ (1u << i))) {
                c ^= 1u << i;
                ok = true;
            }
        for (int i = 0; i < 31 && !ok; i++)
            for (int j = i + 1; j < 31 && !ok; j++)
                if (!pocsag_bch_rem(c ^ (1u << i) ^ (1u << j))) {
                    c ^= (1u << i) | (1u << j);
                    ok = true;
                }
        if (!ok)
            return -1;
    }
    uint32_t out = c << 1;
    out |= (uint32_t)(__builtin_popcount(out) & 1);
    int n = __builtin_popcount(out ^ *cw);
    *cw = out;
    return n;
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
    /* pages that ended in this batch, handed on when it proves good */
    struct pocsag_page done[4];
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
    float avg[64];
    int avg_n, avg_i;
    float sum, last;
    struct pocsag_dec dec[2];
};

struct pocsag {
    struct pocsag_clk clk[3];
};

/* the page received so far is complete: it waits for the end of its batch */
static inline void pocsag_page_end(struct pocsag_dec *d)
{
    if (!d->in_page)
        return;
    d->in_page = false;
    pocsag_text(&d->page, d->msg, d->nmsg);
    if (d->ndone < 4)
        d->done[d->ndone++] = d->page;
}

/* the end of a batch: its pages handed on if it was good, else dropped with
 * the page that runs on (it began in garbage or in noise) */
static inline void pocsag_batch_end(struct pocsag_dec *d)
{
    bool good = d->bad_cw <= 2;

    for (int i = 0; good && i < d->ndone; i++)
        if (d->cb)
            d->cb(d->user, &d->done[i]);
    d->ndone = 0;
    d->bad_cw = 0;
    if (!good)
        d->in_page = false;
}

static inline void pocsag_codeword(struct pocsag_dec *d, uint32_t cw)
{
    int e = pocsag_correct(&cw);

    if (e < 0) {
        d->bad_cw++;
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
            d->ndone = 0;
        }
        return;
    }
    if (++d->cw_bits < 32)
        return;
    d->cw_bits = 0;
    if (d->cw_index == 16) { /* where the next sync word belongs */
        if (__builtin_popcount(d->sr ^ POCSAG_SYNC) <= 2) {
            pocsag_batch_end(d);
            d->cw_index = 0;
        } else { /* the transmission is over: a page still open ends here */
            pocsag_page_end(d);
            pocsag_batch_end(d);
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
    for (int i = 0; i < 3; i++) {
        struct pocsag_clk *c = &p->clk[i];
        c->baud = bauds[i];
        c->fs = fs;
        c->step = bauds[i] / fs;
        c->avg_n = (int)(fs / bauds[i] / 2);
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
        /* the middle of the bit: the average delays the crossings and the
         * middle alike, half a bit after a crossing */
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
            if (d->state) { /* a batch cut short: judged on what came */
                pocsag_page_end(d);
                pocsag_batch_end(d);
            }
            d->state = 0;
        }
}

#endif
