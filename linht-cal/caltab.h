/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * caltab.h: the calibration tables of Setup > Calibration (linht-menu,
 * measured by linht-cal), for every program that uses the SX1255:
 *
 *   rf: rx_dc   the receiver's DC offset        (CAL 2)  subtract
 *   rf: iq_rx   the receiver's IQ correction w  (CAL 5)  z - w conj(z)
 *   rf: iq_tx   the transmitter's IQ correction (CAL 5)  x - v conj(x)
 *
 * Each is "MHZ:RE:IM,MHZ:RE:IM,..." in settings.yaml, ascending, linear in
 * between, the end values beyond. A missing or empty table corrects
 * nothing. The order on receive: the DC, then the IQ correction, then the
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
    float f[CAL_TAB_MAX]; /* MHz */
    float complex v[CAL_TAB_MAX];
};

struct cal_tables {
    struct cal_tab rxdc, rxiq, txiq;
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

/* the value for hz: linear between the points, the end values beyond, 0
 * for an empty table */
static inline float complex cal_tab_at(const struct cal_tab *t, double hz)
{
    float m = (float)(hz / 1e6);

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

/* the IQ correction of a sample with the coefficient of its frequency */
static inline float complex cal_iq(float complex z, float complex w)
{
    return z - w * conjf(z);
}

/* the three tables from settings.yaml (path NULL: the usual one), returns
 * how many have points */
static inline int cal_tables_load(struct cal_tables *c, const char *path)
{
    static const char *const key[3] = { "rx_dc:", "iq_rx:", "iq_tx:" };
    struct cal_tab *tab[3] = { &c->rxdc, &c->rxiq, &c->txiq };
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
        for (int i = 0; i < 3; i++) {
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
