/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "mod.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SLOT_SYM 255
#define DMO_FIRST 17 /* symbols of a DMO burst in the slot */
#define DMO_LEN 235
#define PEAK 1.46f /* of the modulated signal with unit symbols */

bool tx_cal_load(const char *path, float mix_gain, float amplitude,
                 struct tx_cal *cal)
{
    FILE *f = fopen(path, "r");
    struct tx_cal e;
    char line[256];
    bool in = false, found = false;
    float v[3];
    float re[3] = { 0 }, im[3] = { 0 };

    if (!f && errno == ENOENT)
        f = fopen(TX_CAL_DEFAULT, "r");
    if (!f)
        return false;
    memset(&e, 0, sizeof(e));
    for (;;) {
        char *got = fgets(line, sizeof(line), f);
        float g;

        /* a new entry, or the end: was the last one the wanted one? */
        if (!got || sscanf(line, " - mix_gain: %f", &g) == 1) {
            if (in && fabsf(e.mix_gain - mix_gain) < 0.1f &&
                fabsf(e.amplitude - amplitude) < 0.01f) {
                for (int i = 0; i < 3; i++)
                    e.c[i] = re[i] + I * im[i];
                *cal = e;
                found = true;
            }
            if (!got)
                break;
            memset(&e, 0, sizeof(e));
            memset(re, 0, sizeof(re));
            memset(im, 0, sizeof(im));
            e.mix_gain = g;
            in = true;
        } else if (sscanf(line, " amplitude: %f", &g) == 1) {
            e.amplitude = g;
        } else if (sscanf(line, " i_dc: %f", &g) == 1) {
            e.i_dc = g;
            e.has_dc = true;
        } else if (sscanf(line, " q_dc: %f", &g) == 1) {
            e.q_dc = g;
        } else if (sscanf(line, " dpd_re: [%f, %f, %f]", v, v + 1, v + 2) == 3) {
            memcpy(re, v, sizeof(re));
            e.has_dpd = true;
        } else if (sscanf(line, " dpd_im: [%f, %f, %f]", v, v + 1, v + 2) == 3) {
            memcpy(im, v, sizeof(im));
        }
    }
    fclose(f);
    return found;
}

static double rrc(double t)
{
    const double a = 0.35;
    double x;

    if (fabs(t) < 1e-9)
        return 1.0 - a + 4.0 * a / M_PI;
    if (fabs(fabs(t) - 1.0 / (4.0 * a)) < 1e-9) {
        x = (1.0 + 2.0 / M_PI) * sin(M_PI / (4.0 * a)) +
            (1.0 - 2.0 / M_PI) * cos(M_PI / (4.0 * a));
        return a / sqrt(2.0) * x;
    }
    x = sin(M_PI * t * (1.0 - a)) + 4.0 * a * t * cos(M_PI * t * (1.0 + a));
    return x / (M_PI * t * (1.0 - 16.0 * a * a * t * t));
}

static float complex gain(const struct tx_cal *c, float a)
{
    float a2 = a * a;

    return 1 + a2 * (c->c[0] + a2 * (c->c[1] + a2 * c->c[2]));
}

/*
 * The predistorter: for each wanted output level (0..1) the input that gives
 * it, as a complex factor. The inverse of a * |G(a)| up to its maximum.
 */
static void make_lut(float complex *lut, const struct tx_cal *c)
{
    float a = 0, top = 1;

    /* the largest reachable output level */
    for (float x = 0, best = 0; x <= 1.25f; x += 0.001f) {
        float y = x * cabsf(gain(c, x));

        if (y < best)
            break;
        best = y;
        top = y;
    }
    for (int i = 0; i <= MOD_LUT; i++) {
        float want = (float)i / MOD_LUT;

        if (want > top)
            want = top;
        while (a < 1.25f && a * cabsf(gain(c, a)) < want)
            a += 0.0002f;
        if (i == 0) {
            lut[0] = 1;
            continue;
        }
        lut[i] = a / ((float)i / MOD_LUT) * cexpf(-I * cargf(gain(c, a)));
    }
    lut[0] = lut[1];
}

void txcor_init(struct txcor *t, const struct tx_cal *cal, float amplitude)
{
    memset(t, 0, sizeof(*t));
    t->amplitude = amplitude;
    if (cal) {
        t->dc = cal->i_dc + I * cal->q_dc;
        t->amplitude = cal->amplitude;
        if (cal->has_dpd) {
            make_lut(t->lut, cal);
            t->cal = true;
        }
    }
}

float complex txcor_pre(const struct txcor *t, float complex x)
{
    float a = cabsf(x);

    if (a > 1) {
        x /= a;
        a = 1;
    }
    if (t->cal)
        x *= t->lut[(int)(a * MOD_LUT + 0.5f)];
    return x * t->amplitude;
}

float complex txcor_post(const struct txcor *t, float complex x)
{
    /* the modulator's IQ imbalance comes before the PA: corrected after
     * the DPD, the LO leakage last */
    return x - t->iq * conjf(x) + t->dc;
}

float complex txcor_apply(const struct txcor *t, float complex x)
{
    return txcor_post(t, txcor_pre(t, x));
}

void mod_init(struct mod *m, const struct tx_cal *cal, float amplitude)
{
    memset(m, 0, sizeof(*m));
    /* tap k weights the symbol k - MOD_SPAN symbols from the newest - SPAN */
    for (int p = 0; p < MOD_PHASES; p++)
        for (int k = 0; k < MOD_TAPS; k++)
            m->tab[p][k] =
                (float)rrc((double)p / MOD_PHASES + (MOD_SPAN - k));
    m->scale = 1 / PEAK;
    m->amplitude = amplitude;
    if (cal) {
        m->dc = cal->i_dc + I * cal->q_dc;
        m->amplitude = cal->amplitude;
        if (cal->has_dpd) {
            make_lut(m->lut, cal);
            m->cal = true;
        }
    }
}

static float complex shape(const struct mod *m, float complex x)
{
    float a;

    x *= m->scale;
    a = cabsf(x);
    if (a > 1) {
        x /= a;
        a = 1;
    }
    if (m->cal)
        x *= m->lut[(int)(a * MOD_LUT + 0.5f)];
    x *= m->amplitude;
    return x - m->iq * conjf(x) + m->dc; /* as txcor_apply */
}

unsigned mod_slot(struct mod *m, const uint8_t *bits, bool active, bool dmo,
                  float complex out[MOD_MAX])
{
    static const int dphi[4] = { 1, 3, -1, -3 }; /* units of pi/4 */
    unsigned n = 0;

    for (int i = 0; i < SLOT_SYM; i++) {
        bool on = bits && active &&
                  (!dmo || (i >= DMO_FIRST && i < DMO_FIRST + DMO_LEN));
        float complex sym = 0;

        if (on) {
            m->phase += M_PI / 4 * dphi[bits[2 * i] << 1 | bits[2 * i + 1]];
            m->phase = remainder(m->phase, 2 * M_PI);
            sym = cexp(I * m->phase);
        }
        memmove(m->hist, m->hist + 1, sizeof(m->hist) - sizeof(m->hist[0]));
        m->hist[MOD_TAPS - 1] = sym;
        /* samples until the next symbol */
        while (m->ph < MOD_PHASES) {
            float complex acc = 0;

            for (int k = 0; k < MOD_TAPS; k++)
                acc += m->hist[k] * m->tab[m->ph][k];
            out[n++] = shape(m, acc);
            m->ph += 18;
        }
        m->ph -= MOD_PHASES;
    }
    return n;
}
