/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rx.h: the narrowband receiver of the SX1255 that linht-analog (FM, AM and
 * SSB) and linht-digital (DAPNET, APRS, DMR, YSF, NXDN, D-STAR, dPMR)
 * share: the chip set up, the attenuators and the receive AGC, the capture
 * at 125 kS/s with the CAL corrections (DC, IQ imbalance) and what they
 * leave of the DC, the FM channel and discriminator, the noise squelch, and
 * the lines on stdout. Both programs own the SX1255 and hw:SX1255 while
 * they run (linht-zmq-proxy stopped).
 */
#ifndef LINHT_RX_H
#define LINHT_RX_H

#include <alsa/asoundlib.h>
#include <complex.h>
#include <stdbool.h>
#include <stdint.h>

#include "../linht-cal/caltab.h"
#include "../linht-m17/dsp.h"
#include "../rxagc/rx_agc.h"

#define RX_SPI_DEV "/dev/spidev0.0"
#define RX_GPIO_CHIP "/dev/gpiochip0"
#define RX_RST_PIN 22
#define RX_CAPTURE "hw:SX1255"
#define RX_PLAYBACK "hw:SX1255,1"
#define RX_F_MIN 356000000u /* the PLL locks from 356 MHz ... */
#define RX_F_MAX 511999969u /* ... to the top of the frequency register */
#define RX_RATE 125000
#define RX_IF_RATE 25000    /* after the channel filter */
#define RX_BLOCK 1024       /* frames a read at most */

/* one line on stdout, from any thread */
void rx_ev(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
long long rx_mono_ns(void);

/* an RF stream of hw:SX1255, S32 stereo (I, Q): the capture or, with
 * RX_PLAYBACK, the transmitter */
snd_pcm_t *rx_pcm(const char *dev, snd_pcm_stream_t dir, snd_pcm_uframes_t period, snd_pcm_uframes_t buffer,
                  snd_pcm_uframes_t start);

/* the receiver's side of the chip: the frequency correction, the most
 * sensitive gains of the AGC (-l -p -A), the AGC off (-G) */
struct rx_radio {
    float ppm;
    int lna, pga;
    float att0, att1;
    bool noagc;
};

/* the chip and the attenuators taken, the AGC from the gains: 0, -1 when
 * the SX1255 is not there */
int rx_chip_open(const struct rx_radio *r, uint32_t freq, struct rx_agc *agc);
/* a reset, 125 kS/s, the receive frequency, LNA and PGA (linht-analog
 * sets up its transmitter after it) */
void rx_chip_setup(const struct rx_radio *r, uint32_t freq);
/* the receiver to another frequency, in place */
void rx_tune(const struct rx_radio *r, uint32_t freq);
/* the transmitter, the board PA and the red LED off */
void rx_tx_off(void);
void rx_chip_close(void);

/* the capture: the samples corrected by CAL, the DC that is left taken away
 * (about 2.7 s: a carrier on the channel centre stays) */
struct rx_front {
    snd_pcm_t *p;
    int32_t raw[2 * RX_BLOCK];
    double complex dc; /* double: its step is 3e-6 of the signal */
    double pw;         /* the input's power, for STAT */
    long pcnt;
};
int rx_front_open(struct rx_front *f);
/* waits up to 200 ms: the corrected samples in z (RX_BLOCK at most), 0
 * none yet, below 0 the capture failed. The CAL corrections are those of
 * freq and of the PGA gain the AGC set; prog names the program for the
 * level of linht-menu (rx_level.h) */
int rx_front_read(struct rx_front *f, struct rx_agc *agc, const struct cal_tables *ctab, int pga, uint32_t freq,
                  const char *prog, float complex *z);
/* the input level since the last call, dBFS */
double rx_front_level(struct rx_front *f);
void rx_front_close(struct rx_front *f);

/* the FM channel, 125 kS/s to RX_IF_RATE: Carson, 2 x (2.5 + 3) or 2 x
 * (5 + 3) kHz wide */
void rx_fm_channel(struct dsp_cdec *c, bool wide);

/* the discriminator, in units of the peak deviation dev (Hz) */
static inline float rx_disc(float complex y, float complex *prev, float dev)
{
    float f = cargf(y * conjf(*prev)) * (RX_IF_RATE / (2 * (float)M_PI)) / dev;
    *prev = y;
    return f;
}

/* the noise squelch: the second difference of the discriminator, large on
 * noise, small on a carrier, every 20 ms */
struct rx_sq {
    float d1, d2;
    double nacc, yacc;
    int nn;
    float noise;  /* 0 strong signal ... about 1 no signal */
    int settle;   /* blocks before it may open */
    bool open;
    long closing; /* ms when it began to close, 0 not */
};
void rx_sq_init(struct rx_sq *s);
/* a discriminator sample f of channel sample y: true when it opened or
 * closed (SQ line), level 0 always open, 1 to 9 tighter */
bool rx_sq_push(struct rx_sq *s, float f, float complex y, float dev, int level);

#endif
