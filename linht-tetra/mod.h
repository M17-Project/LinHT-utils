/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * pi/4-DQPSK modulator for the SX1255 at 125 kS/s, with the LO (DC) and
 * gain (DPD) correction of tx_cal.yaml. The correction alone (struct
 * txcor) is also used by linht-analog for SSB.
 */
#ifndef MOD_H
#define MOD_H

#include <complex.h>
#include <stdbool.h>
#include <stdint.h>

#define MOD_RATE 125000
#define MOD_SPAN 8                 /* RRC symbols on each side */
#define MOD_TAPS (2 * MOD_SPAN + 2)
#define MOD_PHASES 125             /* 125000 / 18000 = 125 / 18 */
#define MOD_LUT 1024
#define MOD_MAX 1800               /* samples of one slot, at most */

struct tx_cal {
    float mix_gain, amplitude, i_dc, q_dc;
    bool has_dpd;
    bool has_dc; /* i_dc and q_dc of this unit, not in the default file */
    float complex c[3]; /* G(a) = 1 + c0*a^2 + c1*a^4 + c2*a^6 */
};

/* the DPD of one unit for a radio without its own tx_cal.yaml (LinHT-share),
 * with no LO correction (the chip's own) */
#ifndef TX_CAL_DEFAULT
#define TX_CAL_DEFAULT "/usr/share/linht/tx_cal.yaml"
#endif

/* the entry for a mixer gain and amplitude, false if there is none. A path
 * that does not exist: the entry of TX_CAL_DEFAULT (has_dc false) */
bool tx_cal_load(const char *path, float mix_gain, float amplitude,
                 struct tx_cal *cal);

/* the LO (DC) and gain (DPD) correction of a tx_cal entry, for any
 * modulation with a varying envelope */
struct txcor {
    float complex lut[MOD_LUT + 1];
    float complex dc;
    float complex iq; /* the IQ correction (CAL 5), after the DPD, before the DC */
    float amplitude;
    bool cal;
};

/* cal may be NULL: no correction, this amplitude */
void txcor_init(struct txcor *t, const struct tx_cal *cal, float amplitude);
/* one sample of at most unit magnitude to the DAC value */
float complex txcor_apply(const struct txcor *t, float complex x);
/* the same in two parts, for a filter in between (linht-cari: the
 * compensation of the chip's interpolation, ../linht-cal/txcomp.h): the DPD
 * and the amplitude, then the IQ and the LO correction */
float complex txcor_pre(const struct txcor *t, float complex x);
float complex txcor_post(const struct txcor *t, float complex x);

struct mod {
    float tab[MOD_PHASES][MOD_TAPS];
    float complex hist[MOD_TAPS]; /* oldest first */
    float complex lut[MOD_LUT + 1];
    float scale;
    float complex dc;
    float complex iq; /* the IQ correction (CAL 5), after the DPD, before the DC */
    double phase;
    unsigned ph; /* position between symbols, 0..124 */
    bool cal;
    float amplitude;
};

/* cal may be NULL: plain output with this amplitude */
void mod_init(struct mod *m, const struct tx_cal *cal, float amplitude);
/* one slot, returns the number of samples. bits NULL: silence. */
unsigned mod_slot(struct mod *m, const uint8_t *bits, bool active, bool dmo,
                  float complex out[MOD_MAX]);

#endif
