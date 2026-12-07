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
};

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
    static const char *const key[6] = { "rx_dc:", "iq_rx:", "iq_tx:",
                                        "iq_rx_pga:", "iq_tx_mix:", "tx_dc_mix:" };
    struct cal_tab *tab[6] = { &c->rxdc, &c->rxiq, &c->txiq,
                               &c->rxiq_pga, &c->txiq_mix, &c->txdc_mix };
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
        for (int i = 0; i < 6; i++) {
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
