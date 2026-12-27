/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_wspr: the WSPR receive chain of linht-ft8 without hardware. WSPR
 * transmissions built with wsprd's own encoder (the example callsigns of
 * the WSJT documentation), as USB signals at 125 kS/s with noise, through
 * usb.c and wspr_rx.c, decoded with wsprd.
 */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wsprd.h>
#include <wsprsim_utils.h>

#include "usb.h"
#include "wspr_rx.h"

#define FS USB_FS_IN
#define T0 1798380000.0 /* an even minute */
#define DIAL 432300000u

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

struct tx {
    unsigned char sym[162];
    double off; /* Hz from the WSPR centre (audio 1500 Hz) */
    double ph;
};

static void encode(struct tx *t, const char *msg, double off)
{
    static char hashtab[32768 * 13], loctab[32768 * 5];
    char m[32];

    snprintf(m, sizeof(m), "%s", msg);
    if (get_wspr_channel_symbols(m, hashtab, loctab, t->sym) < 0) {
        printf("cannot encode %s\n", msg);
        exit(2);
    }
    t->off = off;
    t->ph = 0;
}

static struct ftx_msg got[50];
static int ngot;

/* secs of signal from t0: the transmissions start 1 s after each even
 * minute, at snr_db in 2500 Hz */
static void run(double t0, double secs, struct tx *txs, int ntx, double snr_db)
{
    static struct usb_dem u;
    static struct wspr_rx w;
    const double sym_s = 256.0 / 375.0, df = 375.0 / 256.0;
    const double sig = sqrt(1.0 / (pow(10, snr_db / 10) * 2500.0 / FS) / 2);
    const long len = (long)(secs * FS);
    static float complex x[8192];
    static float audio[8192 / 10 + 2];
    static float complex iq[8192 / 10 + 2];
    long nout = 0;

    ngot = 0;
    usb_init(&u);
    wspr_rx_init(&w);
    for (long i0 = 0; i0 < len; i0 += 8192) {
        int n = (int)(len - i0 < 8192 ? len - i0 : 8192);
        for (int k = 0; k < n; k++) {
            double ts = t0 + (double)(i0 + k) / FS, into = fmod(ts, WSPR_SLOT) - 1.0;
            float complex v = (float)(sig * gauss()) + I * (float)(sig * gauss());
            int s = (int)floor(into / sym_s);
            for (int j = 0; j < ntx && s >= 0 && s < 162; j++) {
                double f = USB_LO_HZ + 1500 + txs[j].off + (txs[j].sym[s] - 1.5) * df;
                txs[j].ph += 2 * M_PI * f / FS;
                v += cexpf(I * (float)txs[j].ph);
            }
            x[k] = v;
        }
        int m = usb_push(&u, x, n, audio, iq);
        struct wspr_snap snap;
        if (wspr_rx_push(&w, iq, m, t0 + (double)nout / USB_FS_OUT, &snap)) {
            ngot += wspr_decode_snap(&snap, DIAL, got + ngot, 50 - ngot);
            wspr_snap_free(&snap);
        }
        nout += m;
    }
    wspr_rx_free(&w);
    usb_free(&u);
    for (int k = 0; k < ngot; k++)
        printf("     %+4.0f %+5.1f %7.1f %s\n", (double)got[k].snr, (double)got[k].dt, (double)got[k].freq,
               got[k].text);
}

static int has(const char *text, double audio_hz, double slot)
{
    for (int k = 0; k < ngot; k++)
        if (!strcmp(got[k].text, text) && fabs(got[k].freq - audio_hz) < 2 && fabs(got[k].slot - slot) < 0.01)
            return 1;
    return 0;
}

int main(void)
{
    struct tx t[2];

    srand(1);
    encode(&t[0], "K1ABC FN42 37", -50);
    encode(&t[1], "W9XYZ EN37 30", 60);
    run(T0, 120, t, 2, -20);
    check(has("K1ABC FN42 37", 1450, T0) && has("W9XYZ EN37 30", 1560, T0),
          "two WSPR messages at -20 dB in 2500 Hz: text and audio frequency right");
    check(ngot == 2, "no other decodes");
    encode(&t[0], "K1ABC FN42 37", 0);
    run(T0 + 5, 235, t, 1, -15);
    check(ngot == 1 && has("K1ABC FN42 37", 1500, T0 + 120), "a slot joined 5 s late: skipped, the next one decoded");
    printf("%s\n", fails ? "FAILED" : "all right");
    return fails != 0;
}
