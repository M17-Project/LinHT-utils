/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_aprs: aprs.h against AX.25 frames built here as AFSK 1200 on the
 * discriminator (preamble, bit stuffing, NRZI, phase continuous tones),
 * with noise, a frequency offset and a louder or softer mark tone. The
 * packets are examples of the APRS Protocol Reference 1.0.1 and a Mic-E
 * one built after it; the expected values are what aprslib 0.7.2 (an
 * independent parser) makes of the same packets.
 */
#include <stdio.h>

#include "aprs.h"

#define FS 25000.0

static int fails;

static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fails += !ok;
}

static double gauss(void)
{
    double u = (rand() + 1.0) / (RAND_MAX + 2.0), v = (rand() + 1.0) / (RAND_MAX + 2.0);
    return sqrt(-2 * log(u)) * cos(2 * M_PI * v);
}

/* an address field: CALL-SSID, shifted, the last one marked */
static int addr(uint8_t *b, const char *call, bool last)
{
    char c[7] = "      ";
    int ssid = 0;
    const char *dash = strchr(call, '-');
    int n = dash ? (int)(dash - call) : (int)strlen(call);
    memcpy(c, call, (size_t)n);
    if (dash)
        ssid = atoi(dash + 1);
    for (int i = 0; i < 6; i++)
        b[i] = (uint8_t)(c[i] << 1);
    b[6] = (uint8_t)(0x60 | ssid << 1 | (last ? 1 : 0));
    return 7;
}

/* src>dst[,digi]:info as an AX.25 UI frame with its FCS */
static int frame(uint8_t *f, const char *src, const char *dst, const char *digi, const char *info)
{
    int n = 0;
    n += addr(f + n, dst, false);
    n += addr(f + n, src, !digi);
    if (digi)
        n += addr(f + n, digi, true);
    f[n++] = 0x03;
    f[n++] = 0xF0;
    memcpy(f + n, info, strlen(info));
    n += (int)strlen(info);
    uint16_t c = aprs_fcs(f, n);
    f[n++] = (uint8_t)c;
    f[n++] = (uint8_t)(c >> 8);
    return n;
}

struct air {
    double ph, t;  /* tone phase, time in bits */
    int tone;      /* 1 mark, 0 space */
    float mark_db, noise, offset;
    struct aprs *rx;
};

/* one bit after NRZI coding: a 0 changes the tone */
static void send_bit(struct air *a, int bit)
{
    const double spb = FS / APRS_BAUD;
    if (!bit)
        a->tone = !a->tone;
    long from = (long)(a->t * spb), to = (long)((a->t + 1) * spb);
    float amp = a->tone ? (float)pow(10, a->mark_db / 20) : 1.0f;
    for (long i = from; i < to; i++) {
        a->ph += 2 * M_PI * (a->tone ? 1200 : 2200) / FS;
        aprs_push(a->rx, 0.5f * amp * (float)sin(a->ph) + a->offset + a->noise * (float)gauss());
    }
    a->t += 1;
}

static void send_byte(struct air *a, uint8_t b, bool stuff, int *ones)
{
    for (int i = 0; i < 8; i++) {
        int bit = (b >> i) & 1;
        send_bit(a, bit);
        if (!stuff)
            continue;
        *ones = bit ? *ones + 1 : 0;
        if (*ones == 5) { /* a zero after five ones */
            send_bit(a, 0);
            *ones = 0;
        }
    }
}

static void send_frame(struct air *a, const uint8_t *f, int n)
{
    int ones = 0;
    for (int i = 0; i < 40; i++)
        send_byte(a, 0x7E, false, &ones);
    for (int i = 0; i < n; i++)
        send_byte(a, f[i], true, &ones);
    for (int i = 0; i < 3; i++)
        send_byte(a, 0x7E, false, &ones);
    for (int i = 0; i < 100; i++) /* quiet tone after it */
        send_bit(a, 1);
}

static struct aprs_pkt got[16];
static int ngot;

static void on_pkt(void *user, const struct aprs_pkt *p)
{
    (void)user;
    if (ngot < 16)
        got[ngot++] = *p;
}

struct ref {
    const char *src, *dst, *digi, *info, *tnc2;
    bool pos;
    double lat, lon;
    char table, code;
    const char *object, *msg_to, *msg_id, *text;
};

/* aprslib 0.7.2 for each packet (see the top) */
static const struct ref refs[] = {
    { "N0CALL", "APRS", "WIDE1-1", "!4903.50N/07201.75W-Test 001234",
      "N0CALL>APRS,WIDE1-1:!4903.50N/07201.75W-Test 001234", true, 49.05833333333333, -72.02916666666667, '/',
      '-', "", "", "", "Test 001234" },
    { "N0CALL", "APRS", NULL, "!/5L!!<*e7>7P[", "N0CALL>APRS:!/5L!!<*e7>7P[", true, 49.5, -72.75000393777269, '/',
      '>', "", "", "", "" },
    { "N0CALL", "APRS", NULL, ";LEADER   *092345z4903.50N/07201.75W>088/036",
      "N0CALL>APRS:;LEADER   *092345z4903.50N/07201.75W>088/036", true, 49.05833333333333, -72.02916666666667,
      '/', '>', "LEADER", "", "", "088/036" },
    { "N0CALL", "APRS", NULL, ":WU2Z     :Testing{003", "N0CALL>APRS::WU2Z     :Testing{003", false, 0, 0, 0, 0,
      "", "WU2Z", "003", "Testing" },
    { "N0CALL", "APRS", NULL, ">Net Control Center", "N0CALL>APRS:>Net Control Center", false, 0, 0, 0, 0, "", "",
      "", "Net Control Center" },
    { "N0CALL-9", "S32U6T", NULL, "`dI0l`F>/test", "N0CALL-9>S32U6T:`dI0l`F>/test", true, 33.42733333333334,
      -72.75333333333333, '/', '>', "", "", "", "test" },
};
#define NREF (int)(sizeof(refs) / sizeof(refs[0]))

static int same(const struct aprs_pkt *p, const struct ref *r)
{
    if (strcmp(p->tnc2, r->tnc2) || p->pos != r->pos || strcmp(p->object, r->object) ||
        strcmp(p->msg_to, r->msg_to) || strcmp(p->msg_id, r->msg_id) || strcmp(p->text, r->text))
        return 0;
    if (r->pos && (fabs(p->lat - r->lat) > 1e-6 || fabs(p->lon - r->lon) > 1e-6 || p->sym_table != r->table ||
                   p->sym_code != r->code))
        return 0;
    return 1;
}

/* every packet over the air, the decodes against aprslib */
static int run(float mark_db, float noise, float offset, int *right)
{
    struct aprs rx;
    struct air a = { .tone = 1, .mark_db = mark_db, .noise = noise, .offset = offset, .rx = &rx };
    uint8_t f[APRS_MAX_FRAME];

    aprs_init(&rx, FS, on_pkt, NULL);
    ngot = 0;
    for (int k = 0; k < NREF; k++)
        send_frame(&a, f, frame(f, refs[k].src, refs[k].dst, refs[k].digi, refs[k].info));
    *right = 0;
    for (int k = 0; k < NREF && k < ngot; k++) {
        if (same(&got[k], &refs[k]))
            (*right)++;
        else
            printf("     got  %s | pos %d %.6f %.6f %c%c | obj '%s' to '%s' id '%s' text '%s'\n", got[k].tnc2,
                   got[k].pos, got[k].lat, got[k].lon, got[k].sym_table ? got[k].sym_table : ' ',
                   got[k].sym_code ? got[k].sym_code : ' ', got[k].object, got[k].msg_to, got[k].msg_id,
                   got[k].text);
    }
    return ngot;
}

int main(void)
{
    int right, n;
    char what[96];

    srand(1);
    n = run(0, 0, 0, &right);
    check(n == NREF && right == NREF, "six packets, clean: TNC2 text, position, object, message, status, Mic-E");
    static const struct { float mark_db, noise, offset; } cases[] = {
        { 6, 0.05f, 0 }, { -6, 0.05f, 0 }, { 0, 0.1f, 0.3f }, { 3, 0.15f, -0.2f },
    };
    for (int c = 0; c < 4; c++) {
        n = run(cases[c].mark_db, cases[c].noise, cases[c].offset, &right);
        snprintf(what, sizeof(what), "mark %+.0f dB, noise %.2f, offset %+.1f: %d of %d right", cases[c].mark_db,
                 cases[c].noise, cases[c].offset, right, NREF);
        check(n == NREF && right == NREF, what);
    }
    /* a wrong bit: the FCS refuses the frame */
    {
        struct aprs rx;
        struct air a = { .tone = 1, .rx = &rx };
        uint8_t f[APRS_MAX_FRAME];
        int len = frame(f, "N0CALL", "APRS", NULL, ">damaged");
        f[10] ^= 0x04;
        aprs_init(&rx, FS, on_pkt, NULL);
        ngot = 0;
        send_frame(&a, f, len);
        check(ngot == 0 && rx.bad_fcs == 1, "a wrong bit: refused by the FCS");
    }
    /* noise alone: the FCS and the AX.25 checks let nothing through */
    {
        struct aprs rx;
        aprs_init(&rx, FS, on_pkt, NULL);
        ngot = 0;
        for (long i = 0; i < (long)(FS * 300); i++)
            aprs_push(&rx, (float)gauss());
        snprintf(what, sizeof(what), "5 minutes of noise, no packet (%u bad FCS seen)", rx.bad_fcs);
        check(ngot == 0, what);
    }
    printf("%s\n", fails ? "FAILED" : "all right");
    return fails != 0;
}
