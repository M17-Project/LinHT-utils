/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * spectrum.h: the power spectrum of the SX1255's receive samples, for the
 * spectrum screen of linht-menu. A thread reads the I/Q samples from ALSA
 * (hw:SX1255, S32_LE, 2 channels) and averages 1024-point FFTs. The span is
 * the sample rate the SX1255 is set to, the caller tunes and sets it.
 */
#ifndef LINHT_SPECTRUM_H
#define LINHT_SPECTRUM_H

#include <complex.h>
#include <stdbool.h>

#define SPEC_W 160 /* pixel columns, the lowest frequency on the left */

/* start reading, 0 or -1 (the sound card is busy or missing). span: the
 * SX1255 rate, 0 for 500 kHz, 1 for 250 kHz, 2 for 125 kHz (the equalizer) */
int spec_start(int span);
void spec_stop(void);
/* the CAL corrections of the receiver for the frequency it is on: its DC
 * offset and its IQ correction (Setup > Calibration), before the DC tracker */
void spec_cal(float complex dc, float complex iq);
/*
 * The mean power per column since the last call, dB relative to a full
 * scale tone: each column is the strongest of its FFT bins. The droop of
 * the SX1255's decimation filters is equalized, the receiver's DC removed.
 * False when no new samples came.
 */
bool spec_take(float db[SPEC_W]);

#endif
