/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * caltab.h: the calibration tables of Setup > Calibration (linht-menu,
 * measured by linht-cal), for every program that uses the SX1255:
 *
 *   rf: rx_dc      the receiver's DC offset          (CAL 2)  subtract
 *   rf: iq_rx      the receiver's IQ correction w    (CAL 5)  z - w conj(z)
 *   rf: iq_tx      the transmitter's IQ correction v (CAL 5)  x - v conj(x)
 *   rf: iq_rx_pga  w against the PGA gain            (CAL 5)  added to iq_rx
 *   rf: iq_tx_mix  v against the mixer gain          (CAL 5)  added to iq_tx
 *   rf: tx_dc_mix  the LO leakage correction against the mixer gain (CAL 1)
 *   rf: tx_levels  the transmit power levels "W:MIX:SCALE,..." (see below)
 *   rf: tx_levels_lin  the same for the linear modes "W:MIX:AMPLITUDE,..."
 *
 * Each is "X:RE:IM,X:RE:IM,..." in settings.yaml, ascending, linear in
 * between, the end values beyond. X is MHz for the first three and dB for
 * the others. A missing or empty table corrects nothing.
 *
 * The IQ imbalance has two parts that add up: the frequency moves its
 * phase part, the gain moves its amplitude part (the PGA on receive, the
 * LNA not at all, the mixer gain on transmit: measured with a B210, the
 * receiver's w is 0.0022 at PGA 0 and 0.0050 at 30, the transmitter's v
 * doubles from mixer -13.5 to -19.5). So iq_rx and iq_tx are measured over
 * the frequency at the gain of the moment of CAL 5 (settings pga_gain,
 * mix_gain), iq_rx_pga and iq_tx_mix at one frequency over the gain, as
 * the difference to that gain: cal_rx_iq() and cal_tx_iq() add them.
 *
 * The order on receive: the DC, then the IQ correction, then the
 * program's own DC tracker (for the drift). On transmit, as the modulator's
 * IQ imbalance comes before the PA: the DPD first, then the IQ correction,
 * then the LO leakage (DC) correction (txcor_apply of linht-tetra/mod.c).
 *
 * Header only, the functions are static: include it where it is used.
 */
#ifndef LINHT_CALTAB_H
#define LINHT_CALTAB_H

#include <complex.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CAL_SETTINGS "/usr/share/linht/settings.yaml"
#define CAL_TAB_MAX 16

struct cal_tab {
    int n;
    float f[CAL_TAB_MAX]; /* MHz, or dB */
    float complex v[CAL_TAB_MAX];
};

struct cal_tables {
    struct cal_tab rxdc, rxiq, txiq;      /* over MHz */
    struct cal_tab rxiq_pga, txiq_mix;    /* over dB, differences */
    struct cal_tab txdc_mix;              /* over dB */
    struct cal_tab txlev;                 /* W: mixer dB + I*scale */
    struct cal_tab txlev_lin;             /* W: mixer dB + I*amplitude */
};

/*
 * Transmit power levels, constant envelope (FM, M17): for W watts the mixer
 * gain MIX (dB) and SCALE, the baseband amplitude against the usual 0.5.
 * Measured with a SHA851A at 435 MHz on 2026-12-08 (40 dB pad measured,
 * RG58 estimated): the PA saturates at about 4.5 W ("5 W"), and below a
 * mixer gain of about -29.5 dB the LO correction (up to 0.75 of full scale)
 * leaves a carrier of its own, so the low levels come from a smaller
 * amplitude. The output varies by about +-1 dB over 420-450 MHz (less at
 * 420, the most near 442 MHz, at full power less at 450): accepted. The
 * defaults here are a reference unit, rf: tx_levels per unit from a
 * measurement of its own (without one: the defaults, unchecked).
 */
#define CAL_TXLEV_N 6
static const float cal_txlev_w[CAL_TXLEV_N] = { 0.1f, 0.2f, 0.5f, 1.0f, 2.0f, 5.0f };
static const float cal_txlev_def[CAL_TXLEV_N][2] = {
    { -25.5f, 0.464f }, { -27.5f, 0.825f }, { -25.5f, 1.002f },
    { -21.5f, 0.963f }, { -17.5f, 0.857f }, { -7.5f, 1.000f },
};

/*
 * The same for the linear modes (TETRA, SSB, CARI): the average power of
 * TETRA at the mixer gain and peak amplitude of a tx_cal.yaml entry with
 * its own DPD (CAL 4 for each). The PA's linear range ends near 2.8 W
 * peak (the 11-20 drive sweep): TETRA averages 1.5 W there (mixer -19.5,
 * amplitude 0.8), but with ACPR -48 dBc against -54 at 1 W, so the top
 * (2 W and 5 W) is 1.2 W: amplitude 0.71, ACPR -53 dBc, SSB 2.5 W PEP. The
 * defaults are a reference unit, measured with the SHA851A's channel
 * power at 435 MHz on 2026-12-08, scaled to the FM levels. Power follows
 * the amplitude squared (-4.3 dB for -4.1 dB).
 */
#define CAL_TXLEV_LIN_MAX_W 1.2f
static const float cal_txlev_lin_def[CAL_TXLEV_N][2] = {
    { -25.5f, 0.37f }, { -23.5f, 0.42f }, { -19.5f, 0.46f },
    { -19.5f, 0.64f }, { -19.5f, 0.71f }, { -19.5f, 0.71f },
};

/* mixer gain and amplitude scale for w watts: the table's point nearest to
 * w, else the default's. false for w <= 0 (no level: the caller's own). */
static inline bool cal_txlev(const struct cal_tables *c, float w, float *mix, float *scale)
{
    int best = -1;
    float d = 1e9f;

    if (w <= 0)
        return false;
    if (c && c->txlev.n) {
        for (int i = 0; i < c->txlev.n; i++)
            if (fabsf(c->txlev.f[i] - w) < d) {
                d = fabsf(c->txlev.f[i] - w);
                best = i;
            }
        *mix = crealf(c->txlev.v[best]);
        *scale = cimagf(c->txlev.v[best]);
        return true;
    }
    for (int i = 0; i < CAL_TXLEV_N; i++)
        if (fabsf(cal_txlev_w[i] - w) < d) {
            d = fabsf(cal_txlev_w[i] - w);
            best = i;
        }
    *mix = cal_txlev_def[best][0];
    *scale = cal_txlev_def[best][1];
    return true;
}

/* mixer gain and peak amplitude of a linear mode for w watts (at most
 * CAL_TXLEV_LIN_MAX_W): rf: tx_levels_lin, else the defaults */
static inline bool cal_txlev_lin(const struct cal_tables *c, float w, float *mix, float *amp)
{
    int best = -1;
    float d = 1e9f;

    if (w <= 0)
        return false;
    if (c && c->txlev_lin.n) {
        for (int i = 0; i < c->txlev_lin.n; i++)
            if (fabsf(c->txlev_lin.f[i] - w) < d) {
                d = fabsf(c->txlev_lin.f[i] - w);
                best = i;
            }
        *mix = crealf(c->txlev_lin.v[best]);
        *amp = cimagf(c->txlev_lin.v[best]);
        return true;
    }
    for (int i = 0; i < CAL_TXLEV_N; i++)
        if (fabsf(cal_txlev_w[i] - w) < d) {
            d = fabsf(cal_txlev_w[i] - w);
            best = i;
        }
    *mix = cal_txlev_lin_def[best][0];
    *amp = cal_txlev_lin_def[best][1];
    return true;
}

/* "MHZ:RE:IM,...", returns the points read */
static inline int cal_tab_parse(const char *s, struct cal_tab *t)
{
    t->n = 0;
    while (s && *s && t->n < CAL_TAB_MAX) {
        float f, re, im;
        if (sscanf(s, "%f:%f:%f", &f, &re, &im) != 3)
            break;
        t->f[t->n] = f;
        t->v[t->n++] = re + I * im;
        s = strchr(s, ',');
        if (s)
            s++;
    }
    return t->n;
}

/* the value at x: linear between the points, the end values beyond, 0 for
 * an empty table */
static inline float complex cal_tab_x(const struct cal_tab *t, float m)
{
    if (t->n == 0)
        return 0;
    if (t->n == 1 || m <= t->f[0])
        return t->v[0];
    for (int i = 0; i < t->n - 1; i++)
        if (m <= t->f[i + 1]) {
            float a = (m - t->f[i]) / (t->f[i + 1] - t->f[i]);
            return t->v[i] + a * (t->v[i + 1] - t->v[i]);
        }
    return t->v[t->n - 1];
}

/* a table over MHz at hz */
static inline float complex cal_tab_at(const struct cal_tab *t, double hz)
{
    return cal_tab_x(t, (float)(hz / 1e6));
}

/* the receiver's IQ correction at hz with the PGA at pga dB */
static inline float complex cal_rx_iq(const struct cal_tables *c, double hz, int pga)
{
    return cal_tab_at(&c->rxiq, hz) + cal_tab_x(&c->rxiq_pga, (float)pga);
}

/* the transmitter's IQ correction at hz with the mixer at mix dB */
static inline float complex cal_tx_iq(const struct cal_tables *c, double hz, float mix)
{
    return cal_tab_at(&c->txiq, hz) + cal_tab_x(&c->txiq_mix, mix);
}

/* the LO leakage correction (the DC added to the baseband) at mixer gain
 * mix, from tx_dc_mix, or dflt (rf: i_dc, q_dc, or a tx_cal.yaml entry)
 * without that table */
static inline float complex cal_tx_dc(const struct cal_tables *c, float mix, float complex dflt)
{
    return c->txdc_mix.n ? cal_tab_x(&c->txdc_mix, mix) : dflt;
}

/* the IQ correction of a sample with the coefficient of its frequency */
static inline float complex cal_iq(float complex z, float complex w)
{
    return z - w * conjf(z);
}

/* the tables from settings.yaml (path NULL: the usual one), returns how
 * many have points */
static inline int cal_tables_load(struct cal_tables *c, const char *path)
{
    static const char *const key[8] = { "rx_dc:", "iq_rx:", "iq_tx:", "iq_rx_pga:", "iq_tx_mix:",
                                        "tx_dc_mix:", "tx_levels:", "tx_levels_lin:" };
    struct cal_tab *tab[8] = { &c->rxdc, &c->rxiq, &c->txiq, &c->rxiq_pga, &c->txiq_mix,
                               &c->txdc_mix, &c->txlev, &c->txlev_lin };
    FILE *f = fopen(path ? path : CAL_SETTINGS, "r");
    char line[1024];
    int found = 0;

    memset(c, 0, sizeof(*c));
    if (!f)
        return 0;
    while (fgets(line, sizeof(line), f)) {
        const char *k = line;
        while (*k == ' ')
            k++;
        for (int i = 0; i < 8; i++) {
            size_t kl = strlen(key[i]);
            if (strncmp(k, key[i], kl))
                continue;
            const char *v = strchr(k + kl, '"');
            if (v && cal_tab_parse(v + 1, tab[i]) > 0)
                found++;
        }
    }
    fclose(f);
    return found;
}

#endif
