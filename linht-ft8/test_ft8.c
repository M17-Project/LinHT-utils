/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_ft8: the receive chain of linht-ft8 without hardware. FT8 and FT4
 * messages (the example callsigns of the WSJT documentation) as USB
 * signals at 125 kS/s, noise and a strong signal in the lower sideband,
 * through usb.c and ftx_rx.c, decoded with ft8_lib. The GFSK pulse is
 * ft8_lib's (demo/gen_ft8.c, MIT, Karlis Goba).
 */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ft8/encode.h>

#include "ftx_rx.h"
#include "usb.h"

#define FS USB_FS_IN
#define T0 1798380000.0 /* a slot start (a multiple of 15 s and of 7.5 s) */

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

/* frequency (Hz) of one GFSK message as ft8_lib shapes it, added at fs to f[] */
static void gfsk_freq(const char *text, int ft4, double f0, double *f, long start, long len)
{
    const float bt = ft4 ? 1.0f : 2.0f, sp = ft4 ? FT4_SYMBOL_PERIOD : FT8_SYMBOL_PERIOD;
    const int nsym = ft4 ? FT4_NN : FT8_NN, ns = (int)(FS * sp + 0.5);
    uint8_t tones[FT8_NN > FT4_NN ? FT8_NN : FT4_NN];
    ftx_message_t m;

    if (ftx_message_encode(&m, NULL, text) != FTX_MESSAGE_RC_OK) {
        printf("cannot encode %s\n", text);
        exit(2);
    }
    if (ft4)
        ft4_encode(m.payload, tones);
    else
        ft8_encode(m.payload, tones);
    float *pulse = malloc(sizeof(float) * 3 * (size_t)ns);
    for (int i = 0; i < 3 * ns; i++) { /* ft8_lib's gfsk_pulse */
        float t = i / (float)ns - 1.5f, k = 5.336446f * bt;
        pulse[i] = (erff(k * (t + 0.5f)) - erff(k * (t - 0.5f))) / 2;
    }
    for (int s = 0; s < nsym; s++)
        for (int j = 0; j < 3 * ns; j++) {
            long i = start + (long)s * ns + j - ns;
            if (i >= 0 && i < len)
                f[i] += tones[s] * pulse[j] / sp; /* tone spacing 1 / symbol period */
        }
    for (long i = start; i < start + (long)nsym * ns && i < len; i++)
        f[i] += f0;
    free(pulse);
}

struct got {
    struct ftx_msg m[32];
    int n;
};

/* signals (freq waveforms) as USB at 125 kS/s, from t0, through the chain */
static struct got *run(double t0, double secs, int ft4, int nmsg, const char *const *texts, const double *f0,
                       double snr_db, double lsb_amp)
{
    static struct got g;
    const long len = (long)(FS * secs);
    struct usb_dem u;
    struct ftx_rx r;
    const double slot = ft4 ? FT4_SLOT_TIME : FT8_SLOT_TIME;
    /* noise: SNR in 2500 Hz for a signal of power 1 */
    double sig = sqrt(1.0 / (pow(10, snr_db / 10) * 2500.0 / FS) / 2);

    memset(&g, 0, sizeof(g));
    usb_init(&u);
    ftx_rx_init(&r, ft4 ? FTX_PROTOCOL_FT4 : FTX_PROTOCOL_FT8);
    /* every message once per slot, 0.5 s after each slot start */
    double first = ceil(t0 / slot) * slot;
    /* each signal by itself, added */
    float complex *x = calloc((size_t)len, sizeof(*x));
    for (int k = 0; k < nmsg; k++) {
        double *one = calloc((size_t)len, sizeof(double));
        for (double s = first; s + slot <= t0 + secs + 1e-6; s += slot)
            gfsk_freq(texts[k], ft4, f0[k], one, (long)((s - t0 + 0.5) * FS), len);
        double ph = 0;
        for (long i = 0; i < len; i++) {
            if (one[i] == 0)
                continue;
            ph += 2 * M_PI * (USB_LO_HZ + one[i]) / FS;
            x[i] += cexpf(I * (float)ph);
        }
        free(one);
    }
    double lph = 0;
    for (long i = 0; i < len; i++) {
        lph += 2 * M_PI * (USB_LO_HZ - 1000) / FS; /* a strong carrier in the lower sideband */
        x[i] += (float)lsb_amp * cexpf(I * (float)lph) + (float)(sig * gauss()) + I * (float)(sig * gauss());
    }
    /* the chain, in blocks as linht-ft8 gets them */
    float audio[1024 / 10 + 2];
    long done_audio = 0;
    for (long i = 0; i < len; i += 1024) {
        int n = (int)(len - i < 1024 ? len - i : 1024);
        int m = usb_push(&u, x + i, n, audio, NULL);
        struct ftx_snap snap;
        /* the audio is late by the filters, about 2 ms: ignored */
        if (ftx_rx_push(&r, audio, m, t0 + (double)done_audio / FTX_FS, &snap)) {
            g.n += ftx_decode(&snap, g.m + g.n, 32 - g.n);
            ftx_snap_free(&snap);
        }
        done_audio += m;
    }
    ftx_rx_free(&r);
    usb_free(&u);
    free(x);
    return &g;
}

/* tol: half the frequency step of the waterfall (FT8 3.1 Hz, FT4 10.4 Hz) */
static int has(const struct got *g, const char *text, double f0, double slot, double tol)
{
    for (int i = 0; i < g->n; i++)
        if (!strcmp(g->m[i].text, text) && fabs(g->m[i].freq - f0) < tol && fabs(g->m[i].dt) < 0.2 &&
            fabs(g->m[i].slot - slot) < 0.01)
            return 1;
    return 0;
}

int main(void)
{
    static const char *const t3[] = { "CQ K1ABC FN42", "K1ABC W9XYZ EN37", "W9XYZ K1ABC -12" };
    static const double f3[] = { 600, 1200, 1850 };
    struct got *g;

    srand(1);
    g = run(T0, 15, 0, 3, t3, f3, 0, 3.0);
    for (int i = 0; i < g->n; i++)
        printf("     %+5.1f %+4.2f %4.0f %s\n", (double)g->m[i].snr, (double)g->m[i].dt, (double)g->m[i].freq,
               g->m[i].text);
    check(g->n == 3 && has(g, t3[0], 600, T0, 4) && has(g, t3[1], 1200, T0, 4) && has(g, t3[2], 1850, T0, 4),
          "FT8: three messages, text, audio frequency and DT right");
    check(g->n == 3, "a strong carrier in the lower sideband: no extra decode");
    g = run(T0, 15, 0, 1, t3, f3, -15, 0);
    check(g->n == 1 && has(g, t3[0], 600, T0, 4), "FT8 at -15 dB in 2500 Hz: decoded");
    g = run(T0 + 1, 29, 0, 1, t3 + 1, f3 + 1, 0, 0);
    check(g->n == 1 && has(g, t3[1], 1200, T0 + 15, 4), "a slot joined 1 s late: skipped, the next one decoded");
    g = run(T0, 7.5, 1, 1, t3 + 2, f3 + 2, 0, 0);
    for (int i = 0; i < g->n; i++)
        printf("     %+5.1f %+4.2f %4.0f %s\n", (double)g->m[i].snr, (double)g->m[i].dt, (double)g->m[i].freq,
               g->m[i].text);
    check(g->n == 1 && has(g, t3[2], 1850, T0, 6), "FT4: decoded");
    printf("%s\n", fails ? "FAILED" : "all right");
    return fails != 0;
}
