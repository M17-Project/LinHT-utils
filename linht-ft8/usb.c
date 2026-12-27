/* SPDX-License-Identifier: GPL-3.0-or-later */
/* USB demodulator for the WSJT modes, see usb.h */
#include "usb.h"

#include <math.h>
#include <stdlib.h>

#define MID_HZ USB_MID_HZ

/* low pass at fc, down at stop, Hamming windowed sinc, rates in Hz */
bool usb_fir_init(struct fir_dec *f, double fs, double fc, double stop, int dec)
{
    double sum = 0;

    f->ntap = ((int)(3.3 * fs / (stop - fc))) | 1;
    f->dec = dec;
    f->pos = f->phase = 0;
    f->taps = calloc((size_t)f->ntap, sizeof(*f->taps));
    f->hist = calloc(2 * (size_t)f->ntap, sizeof(*f->hist));
    if (!f->taps || !f->hist)
        return false;
    for (int i = 0; i < f->ntap; i++) {
        double t = i - (f->ntap - 1) / 2.0;
        double v = t == 0 ? 2 * fc / fs : sin(2 * M_PI * fc / fs * t) / (M_PI * t);
        v *= 0.54 - 0.46 * cos(2 * M_PI * i / (f->ntap - 1));
        f->taps[i] = (float)v;
        sum += v;
    }
    for (int i = 0; i < f->ntap; i++)
        f->taps[i] /= (float)sum;
    return true;
}

/* one sample in, true when *y is an output sample */
bool usb_fir_push(struct fir_dec *f, float complex x, float complex *y)
{
    f->hist[f->pos] = f->hist[f->pos + f->ntap] = x;
    if (++f->pos == f->ntap)
        f->pos = 0;
    if (++f->phase < f->dec)
        return false;
    f->phase = 0;
    const float complex *h = f->hist + f->pos;
    float complex a = 0;
    for (int t = 0; t < f->ntap; t++)
        a += f->taps[t] * h[t]; /* symmetric taps */
    *y = a;
    return true;
}

bool usb_init(struct usb_dem *u)
{
    /* after the shift the audio is +-1400 Hz around 0: first down to
     * 25 kS/s (keep 5 kHz, folding starts at 20 kHz), then to 12.5 kS/s
     * with the sideband filter itself (1450 Hz, down at 2500 Hz) */
    if (!usb_fir_init(&u->a, USB_FS_IN, 5000, 20000, 5) || !usb_fir_init(&u->b, USB_FS_IN / 5, 1450, 2500, 2)) {
        usb_free(u);
        return false;
    }
    u->osc1 = u->osc2 = 1;
    u->step1 = cexp(-I * 2 * M_PI * (USB_LO_HZ + MID_HZ) / USB_FS_IN);
    u->step2 = cexp(I * 2 * M_PI * MID_HZ / USB_FS_OUT);
    u->renorm = 0;
    return true;
}

void usb_fir_free(struct fir_dec *f)
{
    free(f->taps);
    free(f->hist);
    f->taps = NULL;
    f->hist = NULL;
}

void usb_free(struct usb_dem *u)
{
    usb_fir_free(&u->a);
    usb_fir_free(&u->b);
}

int usb_push(struct usb_dem *u, const float complex *x, int n, float *audio, float complex *iq)
{
    int m = 0;

    for (int i = 0; i < n; i++) {
        float complex y, z;
        u->osc1 *= u->step1;
        if (!usb_fir_push(&u->a, x[i] * (float complex)u->osc1, &y) || !usb_fir_push(&u->b, y, &z))
            continue;
        u->osc2 *= u->step2;
        if (iq)
            iq[m] = z;
        audio[m++] = 2 * crealf(z * (float complex)u->osc2);
    }
    if ((u->renorm += n) > 100000) { /* keep the oscillators on the unit circle */
        u->osc1 /= cabs(u->osc1);
        u->osc2 /= cabs(u->osc2);
        u->renorm = 0;
    }
    return m;
}
