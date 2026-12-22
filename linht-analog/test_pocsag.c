/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_pocsag.c: pocsag.h against pages built here, as a transmitter sends
 * them: preamble, batches, idle codewords, FSK into the discriminator at
 * 25 kS/s. Builds on the PC: make test
 */
#include "pocsag.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define FS 25000.0

static int fails;
static struct pocsag_page got[16];
static int ngot;

static void on_page(void *user, const struct pocsag_page *p)
{
    (void)user;
    if (ngot < 16)
        got[ngot++] = *p;
}

static void check(bool ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fails += !ok;
}

/* ---- the transmitter ---- */

static uint32_t bits_cw[4096];
static int ncw;

static void put_cw(uint32_t cw)
{
    bits_cw[ncw++] = cw;
}

/* the 20-bit message chunks of a text (UTF-8 umlauts to the German codes) */
static int chunks(const char *t, int func, uint32_t *out)
{
    unsigned char c7[512];
    int n = 0, nb = 0, k = 0;
    uint32_t acc = 0;

    while (*t) {
        const unsigned char *u = (const unsigned char *)t;
        unsigned c = *u;
        int len = 1;
        if (u[0] == 0xC3) {
            static const unsigned char from[] = { 0x84, 0x96, 0x9C, 0xA4, 0xB6, 0xBC, 0x9F };
            static const unsigned char to[] = { 0x5B, 0x5C, 0x5D, 0x7B, 0x7C, 0x7D, 0x7E };
            for (int i = 0; i < 7; i++)
                if (u[1] == from[i])
                    c = to[i];
            len = 2;
        }
        c7[n++] = (unsigned char)c;
        t += len;
    }
    if (func == 0) { /* BCD, LSB first */
        for (int i = 0; i < n; i++) {
            unsigned d = c7[i] >= '0' && c7[i] <= '9' ? c7[i] - '0' : c7[i] == ' ' ? 0xC : 0xD;
            for (int b = 0; b < 4; b++) {
                acc = (acc << 1) | ((d >> b) & 1);
                if (++nb == 20) {
                    out[k++] = acc;
                    acc = 0;
                    nb = 0;
                }
            }
        }
        while (nb) { /* padded with spaces */
            unsigned d = 0xC;
            for (int b = 0; b < 4 && nb; b++) {
                acc = (acc << 1) | ((d >> b) & 1);
                if (++nb == 20) {
                    out[k++] = acc;
                    acc = 0;
                    nb = 0;
                }
            }
        }
        return k;
    }
    c7[n++] = 0x04; /* EOT */
    for (int i = 0; i < n; i++)
        for (int b = 0; b < 7; b++) {
            acc = (acc << 1) | ((c7[i] >> b) & 1);
            if (++nb == 20) {
                out[k++] = acc;
                acc = 0;
                nb = 0;
            }
        }
    if (nb)
        out[k++] = acc << (20 - nb);
    return k;
}

/* codewords of one transmission: pages one after another, sync words every
 * 16 codewords, idle to the end of the last batch */
static void build(const uint32_t *ric, const int *func, const char *const *text, int npages)
{
    uint32_t cw[1024];
    int n = 0;

    ncw = 0;
    for (int p = 0; p < npages; p++) {
        int frame = (int)(ric[p] & 7);
        while (n % 16 != frame * 2) /* the address in its frame */
            cw[n++] = POCSAG_IDLE;
        uint32_t a = ((ric[p] >> 3) << 2) | (uint32_t)func[p];
        cw[n++] = pocsag_encode_cw(a);
        uint32_t m[256];
        int k = chunks(text[p], func[p], m);
        for (int i = 0; i < k; i++)
            cw[n++] = pocsag_encode_cw((1u << 20) | m[i]);
    }
    cw[n++] = POCSAG_IDLE;
    while (n % 16)
        cw[n++] = POCSAG_IDLE;
    for (int i = 0; i < n; i++) {
        if (i % 16 == 0)
            put_cw(POCSAG_SYNC);
        put_cw(cw[i]);
    }
}

static int gap_at, gap_len; /* bits sent as nothing */
static uint32_t rng = 12345;
static double urand(void)
{
    rng = rng * 1103515245u + 12345u;
    return ((rng >> 8) & 0xFFFFFF) / 16777216.0;
}
static double grand(void)
{
    double u = urand() + 1e-12, v = urand();
    return sqrt(-2 * log(u)) * cos(2 * M_PI * v);
}

/* flips: bits to flip in each codeword (not in the sync words) */
static void send(int baud, bool invert, double dc, double noise, int flips)
{
    struct pocsag dec;
    double t = 0, spb = FS / baud;
    int nbits = 576 + ncw * 32 + 64;

    ngot = 0;
    pocsag_init(&dec, FS, on_page, NULL);
    for (int i = 0; i < (int)FS / 10; i++) /* a little noise first */
        pocsag_push(&dec, (float)(noise * grand()));
    for (int b = 0; b < nbits; b++) {
        int bit;
        if (b < 576)
            bit = b & 1 ? 0 : 1;
        else if (b < 576 + ncw * 32) {
            int k = (b - 576) / 32, j = 31 - (b - 576) % 32;
            uint32_t w = bits_cw[k];
            if (flips && w != POCSAG_SYNC)
                for (int f = 0; f < flips; f++)
                    w ^= 1u << ((k * 7 + f * 11) % 32);
            bit = (int)((w >> j) & 1);
        } else
            bit = 0;
        double level = (bit ? -1.0 : 1.0) * (invert ? -1 : 1);
        if (gap_len && b >= gap_at && b < gap_at + gap_len)
            level = 0;
        for (; t < (b + 1) * spb; t += 1)
            pocsag_push(&dec, (float)(1.8 * level + dc + noise * grand()));
    }
    for (int i = 0; i < (int)FS / 10; i++)
        pocsag_push(&dec, (float)(noise * grand()));
    pocsag_flush(&dec);
}

static bool one(uint32_t ric, int func, const char *text)
{
    return ngot == 1 && got[0].ric == ric && got[0].func == func && !got[0].damaged &&
           !strcmp(got[0].text, text);
}

int main(void)
{
    const char *hello = "Hello DAPNET, \u00e4\u00f6\u00fc \u00c4\u00d6\u00dc \u00df!";
    uint32_t r1[] = { 1234567 };
    int f3[] = { 3 }, f0[] = { 0 };
    const char *t1[] = { hello };

    build(r1, f3, t1, 1);
    send(1200, false, 0, 0, 0);
    check(one(1234567, 3, hello), "1200 bit/s, alphanumeric with umlauts");
    if (ngot)
        printf("     got RIC %u func %d \"%s\" errors %d\n", got[0].ric, got[0].func, got[0].text,
               got[0].errors);

    send(512, false, 0, 0, 0);
    check(one(1234567, 3, hello), "512 bit/s");
    send(2400, false, 0, 0, 0);
    check(one(1234567, 3, hello), "2400 bit/s");
    send(1200, true, 0, 0, 0);
    check(one(1234567, 3, hello), "1200 bit/s, inverted");

    send(1200, false, 0, 0, 2);
    check(one(1234567, 3, hello) && got[0].errors > 0, "2 bit errors in every codeword, corrected");

    send(1200, false, 0.4, 0.6, 0);
    check(one(1234567, 3, hello), "carrier offset (0.4 of the deviation) and noise");
    send(1200, false, 0.8, 0.6, 0);
    check(one(1234567, 3, hello), "carrier offset (0.8 of the deviation, 2 kHz on the air) and noise");
    send(512, false, -0.8, 0.6, 0);
    check(one(1234567, 3, hello), "512 bit/s, offset -0.8 of the deviation");

    const char *num[] = { "0170 123 4567" };
    uint32_t r2[] = { 2504 };
    build(r2, f0, num, 1);
    send(1200, false, 0, 0, 0);
    check(one(2504, 0, "0170 123 4567"), "numeric page");

    /* time: the frames of the RIC, and a page over several batches */
    char longt[201];
    for (int i = 0; i < 200; i++)
        longt[i] = (char)('A' + i % 26);
    longt[200] = '\0';
    const char *t3[] = { "first", longt, "third" };
    uint32_t r3[] = { 8, 1000 + 7, 4520 };
    int f3b[] = { 3, 3, 3 };
    build(r3, f3b, t3, 3);
    send(1200, false, 0, 0.3, 0);
    check(ngot == 3 && got[0].ric == 8 && !strcmp(got[0].text, "first") && got[1].ric == 1007 &&
              !strcmp(got[1].text, longt) && got[2].ric == 4520 && !strcmp(got[2].text, "third"),
          "three pages, one over several batches");

    /* 3 bit errors in one codeword of the text: the page must not come out
     * as ok with a wrong character (it did before the parity was checked) */
    {
        const char *t4[] = { "ABCDEFGHIJKLMNOPQRSTUVWXYZ" };
        uint32_t r4[] = { 1234567 };
        build(r4, f3, t4, 1);
        for (int k = 0; k < ncw; k++)
            if (bits_cw[k] != POCSAG_SYNC && (bits_cw[k] & 0x80000000u)) { /* the first message codeword */
                bits_cw[k] ^= (1u << 5) | (1u << 13) | (1u << 22);
                break;
            }
        send(1200, false, 0, 0, 0);
        bool wrong = false;
        for (int i = 0; i < ngot; i++)
            wrong |= strcmp(got[i].text, t4[0]) != 0;
        check(!wrong, "3 errors in one codeword: no page with a wrong text");
    }

    /* a 50 ms gap in the middle of the second of three pages (60 bits): the
     * first and the third still come out */
    {
        uint32_t r5[] = { 8, 1000 + 7, 4520 };
        build(r5, f3b, t3, 3);
        gap_at = 576 + 32 * 20; gap_len = 60;
        send(1200, false, 0, 0.3, 0);
        gap_len = 0;
        bool first = false, third = false;
        for (int i = 0; i < ngot; i++) {
            first |= got[i].ric == 8 && !strcmp(got[i].text, "first");
            third |= got[i].ric == 4520 && !strcmp(got[i].text, "third");
        }
        check(first && third, "a 50 ms gap: the pages beside it come out");
    }

    /* the end of a transmission in the middle of a batch, then noise: no
     * page without text */
    {
        build(r1, f3, t1, 1);
        ncw -= 8; /* the last 8 codewords of the batch never come */
        send(1200, false, 0, 1.0, 0);
        bool stray = false;
        for (int i = 0; i < ngot; i++) {
            stray |= !got[i].text[0];
            if (!got[i].text[0])
                printf("     stray: RIC %u func %d baud %d errors %d\n", got[i].ric, got[i].func, got[i].baud, got[i].errors);
        }
        check(!stray, "noise after a cut transmission: no empty pages");
    }

    /* weak: the share of 20 pages that come out right at a lot of noise */
    {
        int right = 0;
        uint32_t r6[] = { 1234567 };
        const char *t6[] = { "weak signal test page" };
        build(r6, f3, t6, 1);
        for (int k = 0; k < 20; k++) {
            send(1200, false, 0, 2.2, 0);
            right += one(1234567, 3, t6[0]);
        }
        printf("     noise 2.2: %d of 20 pages right\n", right);
        check(right >= 10, "a weak signal (noise 2.2 times the deviation)");
    }

    /* noise: 5 minutes, nothing may come out */
    {
        struct pocsag dec;
        ngot = 0;
        pocsag_init(&dec, FS, on_page, NULL);
        for (long i = 0; i < (long)FS * 300; i++)
            pocsag_push(&dec, (float)(1.5 * grand()));
        pocsag_flush(&dec);
        check(ngot == 0, "5 minutes of noise, no page");
    }

    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
