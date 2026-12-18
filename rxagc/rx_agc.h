/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rx_agc.h: the receive AGC of the LinHT. It runs in the program that holds
 * the SX1255 and the attenuators (linht-tetra, linht-menu, gui_test): the
 * libraries keep their GPIO lines while a program runs, so no other program
 * can set the gains. The level comes from rx_level.h, from whichever program
 * reads the samples (for M17 that is zmq_proxy, while gui_test holds the
 * chip).
 *
 * The gains of settings.yaml are the most sensitive setting. The AGC takes
 * gain away in this order: PGA down to 24 dB (if it is set higher), LNA down
 * to 24 dB, the first and the second attenuator in 2 dB steps up to 31.5 dB,
 * then the rest of the LNA, and gives it back in the reverse order.
 *
 * Why (measured with a B210 at 433.4 MHz, 2026-12-17): with the LNA at 48 dB
 * the stages after it compress by 1 dB at about -37 dBm, whatever the PGA
 * (a rough level, the source was not calibrated, it may be 10 dB less).
 * The LNA comes first because it costs less sensitivity than the attenuators
 * for the same protection: 1.3 against 5.6 dB for the first 6 dB, 5.0 against
 * 11.2 dB for 12 dB. The attenuators are for what overloads the LNA itself.
 *
 * The stage in front of the PGA clips at a fixed level, which the samples
 * show as about -23 dBFS plus the PGA gain. With 24 dB that is full scale, so
 * an overload of it is seen as clipping. Less PGA gain does not help against
 * it and hides it: with 16 dB a signal of 5 W next to the antenna was clipped
 * at -7.5 dBFS and looked fine. So the AGC leaves the PGA at 24 dB, and with
 * a lower setting its levels below go down with the PGA.
 *
 * At full scale it takes 12 dB at once, and 24 dB if the next level is still at
 * full scale, above -6 dBFS 6 dB, above -12 dBFS 2 dB. It uses the next level
 * that has only samples from after the change, about 100 ms later (measured:
 * a change is in the samples within one period of 50 ms). After 1 s below
 * -30 dBFS it gives back as much as brings the largest level of that second to
 * -20 dBFS, at least one step: one step at a time left the receiver deaf for
 * more than a minute after a strong signal. Without fresh levels (nothing
 * reads, a transmission) it holds. Its state is in /run/linht/rx-agc for the
 * screens.
 *
 * Header only: include it in one source file of the program, link
 * libsx1255 and liblinht-ctrl (the program does already).
 */
#ifndef LINHT_RX_AGC_H
#define LINHT_RX_AGC_H

#include <math.h>
#include <stdbool.h>
#include <stdio.h>

#include <liblinht-ctrl.h>
#include <sx1255.h>

#include "rx_level.h"

#define RX_AGC_STATE RX_LEVEL_DIR "/rx-agc"
#define RX_AGC_MAX_STEPS 80
#define RX_AGC_CLIP -1.0f   /* dBFS: take 12 dB */
#define RX_AGC_HIGH -6.0f   /* dBFS: take 6 dB */
#define RX_AGC_TOP -12.0f   /* dBFS: take 2 dB */
#define RX_AGC_LOW -30.0f   /* dBFS: below it for RX_AGC_RELEASE_S, give gain back */
#define RX_AGC_BACK -20.0f  /* dBFS: the level after giving gain back */
#define RX_AGC_PGA 24       /* dB: below it the levels above go down with the PGA */
#define RX_AGC_RELEASE_S 1.0
#define RX_AGC_SETTLE_S 0.08 /* after a change: one period of rx_level.h and 30 ms */
#define RX_AGC_HOLD_S 0.3    /* after a transmission: the buffered samples pass */

struct rx_agc_gain {
    int lna, pga;       /* dB as libsx1255 takes them */
    double att0, att1;  /* dB */
    float red;          /* reduction from the most sensitive step, dB */
};

struct rx_agc {
    bool enabled, hold, applied;
    bool clipped;             /* the last level was at full scale */
    struct rx_agc_gain step[RX_AGC_MAX_STEPS];
    int n, i;                 /* steps, the current one */
    const struct rx_level *lvl;
    uint32_t seen;            /* sequence of the last level used */
    double settle, low_since, written;
    float peak;
    float low_peak;           /* the largest level since low_since */
    char who[16];
};

/* the gains the LNA has, dB */
static const int rx_agc_lna[] = { 48, 42, 36, 24, 12, 0 };
#define RX_AGC_LNAS ((int)(sizeof(rx_agc_lna) / sizeof(rx_agc_lna[0])))

/* the steps from the most sensitive gains (settings.yaml) down */
static inline void rx_agc_init(struct rx_agc *a, bool enabled, int lna, int pga, double att0,
                               double att1)
{
    struct rx_agc_gain g = { lna, pga, att0, att1, 0 };
    float red = 0;
    int l = 0;

    /* what libsx1255 makes of the setting: the nearest one */
    while (l < RX_AGC_LNAS - 1 && 2 * lna <= rx_agc_lna[l] + rx_agc_lna[l + 1])
        l++;
    g.lna = rx_agc_lna[l];

    memset(a, 0, sizeof(*a));
    a->enabled = enabled;
    a->step[a->n++] = g;
    while (a->n < RX_AGC_MAX_STEPS) {
        float d;
        if (g.pga >= RX_AGC_PGA + 2) {
            g.pga -= 2;
            d = 2;
        } else if (g.lna > 24) {
            d = (float)(g.lna - rx_agc_lna[l + 1]);
            g.lna = rx_agc_lna[++l];
        } else if (g.att0 <= 29.5) {
            g.att0 += 2;
            d = 2;
        } else if (g.att1 <= 29.5) {
            g.att1 += 2;
            d = 2;
        } else if (g.lna > 0) {
            d = (float)(g.lna - rx_agc_lna[l + 1]);
            g.lna = rx_agc_lna[++l];
        } else {
            break;
        }
        red += d;
        g.red = red;
        a->step[a->n++] = g;
    }
}

static inline void rx_agc_set(struct rx_agc *a, int i)
{
    const struct rx_agc_gain *g = &a->step[i];
    const struct rx_agc_gain *o = &a->step[a->i];

    if (!a->applied || g->lna != o->lna)
        sx1255_set_lna_gain((uint8_t)g->lna);
    if (!a->applied || g->pga != o->pga)
        sx1255_set_pga_gain((uint8_t)g->pga);
    if (!a->applied || g->att0 != o->att0)
        linht_ctrl_atten_set(1, g->att0);
    if (!a->applied || g->att1 != o->att1)
        linht_ctrl_atten_set(2, g->att1);
    a->i = i;
    a->applied = true;
}

/* after a reset of the chip, or a program that set its own gains */
static inline void rx_agc_reapply(struct rx_agc *a)
{
    if (!a->enabled)
        return;
    a->applied = false;
    rx_agc_set(a, a->i);
}

/* during the program's own transmission: no change, and after it the
 * levels of the buffered samples from the transmission are not used */
static inline void rx_agc_hold(struct rx_agc *a, bool hold)
{
    if (a->hold && !hold)
        a->settle = rx_level_now() + RX_AGC_HOLD_S;
    a->hold = hold;
}

/* the PGA gain now, dB, dflt without the AGC: the receiver's IQ correction
 * follows it (caltab.h cal_rx_iq) */
static inline int rx_agc_pga(const struct rx_agc *a, int dflt)
{
    return a->enabled && a->n > 0 ? a->step[a->i].pga : dflt;
}

/* reduction now, dB: the screens add it back to show the input level */
static inline float rx_agc_reduction(const struct rx_agc *a)
{
    return a->enabled ? a->step[a->i].red : 0;
}

static inline void rx_agc_write_state(struct rx_agc *a, double now)
{
    const struct rx_agc_gain *g = &a->step[a->i];
    FILE *f;

    a->written = now;
    f = fopen(RX_AGC_STATE ".tmp", "w");
    if (!f)
        return;
    fprintf(f, "enabled %d\nreduction %.0f\nlna %d\npga %d\natt0 %.1f\natt1 %.1f\npeak %.1f\nwho %s\n",
            a->enabled, (double)rx_agc_reduction(a), g->lna, g->pga, g->att0, g->att1,
            (double)a->peak, a->who);
    fclose(f);
    rename(RX_AGC_STATE ".tmp", RX_AGC_STATE);
}

/* call it often (10 to 50 times a second): true when the gains changed */
static inline bool rx_agc_poll(struct rx_agc *a)
{
    struct rx_level l;
    double now = rx_level_now();
    int i = a->i;

    if (now - a->written >= 1)
        rx_agc_write_state(a, now);
    if (!a->enabled)
        return false;
    if (!a->lvl && !(a->lvl = rx_level_map(0)))
        return false;
    if (rx_level_read(a->lvl, &l) != 0 || l.seq == a->seen)
        return false;
    a->seen = l.seq;
    if (a->hold || now - l.mono > 0.5 || l.mono < a->settle) {
        a->low_since = 0;
        return false;
    }
    a->peak = l.peak_dbfs;
    snprintf(a->who, sizeof(a->who), "%s", l.who);
    /* the level as it would be with 24 dB of PGA gain */
    float peak = l.peak_dbfs;
    if (a->step[i].pga < RX_AGC_PGA)
        peak += (float)(RX_AGC_PGA - a->step[i].pga);
    if (peak > RX_AGC_TOP) {
        bool clip = peak > RX_AGC_CLIP;
        float want = a->step[i].red +
                     (clip ? (a->clipped ? 24 : 12) : peak > RX_AGC_HIGH ? 6 : 2);
        a->clipped = clip;
        while (i < a->n - 1 && a->step[i].red < want)
            i++;
        a->low_since = 0;
    } else if (peak < RX_AGC_LOW) {
        a->clipped = false;
        if (!a->low_since) {
            a->low_since = now;
            a->low_peak = peak;
        }
        a->low_peak = fmaxf(a->low_peak, peak);
        if (now - a->low_since >= RX_AGC_RELEASE_S && i > 0) {
            float want = a->step[i].red - (RX_AGC_BACK - a->low_peak);
            i--;
            while (i > 0 && a->step[i - 1].red >= want)
                i--;
            a->low_since = 0;
        }
    } else {
        a->clipped = false;
        a->low_since = 0;
    }
    if (i == a->i)
        return false;
    rx_agc_set(a, i);
    a->settle = now + RX_AGC_SETTLE_S;
    rx_agc_write_state(a, now);
    return true;
}

#endif
