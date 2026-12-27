/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * USB demodulator for the WSJT modes: complex baseband at 125 kS/s with the
 * dial frequency USB_LO_HZ above 0 Hz (the radio tuned that much below, so
 * that its DC and IQ image stay out of the audio) to real audio at
 * 12.5 kS/s, 200 to 3000 Hz of upper sideband. The band is shifted to the
 * middle, decimated in two steps (125 -> 25 -> 12.5 kS/s) and shifted back;
 * the real part is the audio, without the lower sideband.
 */
#ifndef USB_H
#define USB_H

#include <complex.h>
#include <stdbool.h>

#define USB_FS_IN 125000
#define USB_FS_OUT 12500
#define USB_LO_HZ 10000.0 /* the dial frequency, above the tuned one */
#define USB_MID_HZ 1600.0 /* the middle of 200 to 3000 Hz */

struct fir_dec {
    float *taps;
    float complex *hist; /* twice: one piece without wrap-around */
    int ntap, dec, pos, phase;
};

struct usb_dem {
    struct fir_dec a, b;
    double complex osc1, step1, osc2, step2;
    long renorm;
};

/* the decimating low pass of the demodulator, also for WSPR: cutoff fc,
 * down at stop (Hz), keeps every dec-th output; push: true when *y is one */
bool usb_fir_init(struct fir_dec *f, double fs, double fc, double stop, int dec);
bool usb_fir_push(struct fir_dec *f, float complex x, float complex *y);
void usb_fir_free(struct fir_dec *f);

bool usb_init(struct usb_dem *u);
void usb_free(struct usb_dem *u);

/* n samples at 125 kS/s in, audio at 12.5 kS/s out (n / 10 + 1 at most):
 * the number of audio samples. iq, if not NULL, gets the same samples as
 * complex baseband, audio frequency f at f - USB_MID_HZ (for WSPR) */
int usb_push(struct usb_dem *u, const float complex *x, int n, float *audio, float complex *iq);

#endif
