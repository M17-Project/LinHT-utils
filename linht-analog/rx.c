/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rx.c: the narrowband receiver of linht-analog and linht-digital (rx.h),
 * taken out of linht-analog.c as it was.
 */
#include <liblinht-ctrl.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sx1255.h>
#include <time.h>

#include "rx.h"
#include "../rxagc/rx_level.h"

static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;

void rx_ev(const char *fmt, ...)
{
    va_list ap;

    pthread_mutex_lock(&out_lock);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
    pthread_mutex_unlock(&out_lock);
}

long long rx_mono_ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

snd_pcm_t *rx_pcm(const char *dev, snd_pcm_stream_t dir, snd_pcm_uframes_t period, snd_pcm_uframes_t buffer,
                  snd_pcm_uframes_t start)
{
    snd_pcm_t *p;
    snd_pcm_hw_params_t *hw;
    snd_pcm_sw_params_t *sw;
    unsigned rate = 96000; /* nominal, the SX1255 is the clock master */
    int r = snd_pcm_open(&p, dev, dir, 0);

    if (r < 0) {
        rx_ev("ERR %s: %s", dev, snd_strerror(r));
        return NULL;
    }
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_sw_params_alloca(&sw);
    snd_pcm_hw_params_any(p, hw);
    if ((r = snd_pcm_hw_params_set_access(p, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
        (r = snd_pcm_hw_params_set_format(p, hw, SND_PCM_FORMAT_S32_LE)) < 0 ||
        (r = snd_pcm_hw_params_set_channels(p, hw, 2)) < 0 ||
        (r = snd_pcm_hw_params_set_rate_near(p, hw, &rate, NULL)) < 0 ||
        (r = snd_pcm_hw_params_set_period_size_near(p, hw, &period, NULL)) < 0 ||
        (r = snd_pcm_hw_params_set_buffer_size_near(p, hw, &buffer)) < 0 ||
        (r = snd_pcm_hw_params(p, hw)) < 0) {
        rx_ev("ERR %s: %s", dev, snd_strerror(r));
        snd_pcm_close(p);
        return NULL;
    }
    snd_pcm_sw_params_current(p, sw);
    snd_pcm_sw_params_set_start_threshold(p, sw, start);
    snd_pcm_sw_params_set_avail_min(p, sw, period);
    snd_pcm_sw_params(p, sw);
    snd_pcm_prepare(p);
    return p;
}

/* ---- the chip ------------------------------------------------------------- */

void rx_chip_setup(const struct rx_radio *r, uint32_t freq)
{
    sx1255_reset();
    sx1255_set_rate(SX1255_RATE_125K);
    sx1255_set_rx_freq((uint32_t)llround(freq * (1.0 + r->ppm * 1e-6)));
    sx1255_set_lna_gain((uint8_t)r->lna);
    sx1255_set_pga_gain((uint8_t)r->pga);
}

void rx_tune(const struct rx_radio *r, uint32_t freq)
{
    sx1255_set_rx_freq((uint32_t)llround(freq * (1.0 + r->ppm * 1e-6)));
}

void rx_tx_off(void)
{
    linht_ctrl_pa_enable_set(false); /* board PA first */
    sx1255_enable_tx_pa(false);
    sx1255_enable_tx(false);
    linht_ctrl_tx_rx_switch_set(false);
    linht_ctrl_red_led_set(false);
}

int rx_chip_open(const struct rx_radio *r, uint32_t freq, struct rx_agc *agc)
{
    if (sx1255_init(RX_SPI_DEV, RX_GPIO_CHIP, RX_RST_PIN) != 0)
        return -1;
    rx_chip_setup(r, freq);
    rx_tx_off();
    if (linht_ctrl_atten_init() == 0) {
        linht_ctrl_atten_set(1, r->att0);
        linht_ctrl_atten_set(2, r->att1);
    }
    rx_agc_init(agc, !r->noagc, r->lna, r->pga, r->att0, r->att1);
    return 0;
}

void rx_chip_close(void)
{
    rx_tx_off();
    sx1255_enable_rx(false);
    sx1255_cleanup();
    linht_ctrl_atten_cleanup();
}

/* ---- the capture ---------------------------------------------------------- */

int rx_front_open(struct rx_front *f)
{
    memset(f, 0, sizeof(*f));
    f->p = rx_pcm(RX_CAPTURE, SND_PCM_STREAM_CAPTURE, RX_BLOCK, 16384, 1);
    if (!f->p)
        return -1;
    snd_pcm_start(f->p);
    return 0;
}

int rx_front_read(struct rx_front *f, struct rx_agc *agc, const struct cal_tables *ctab, int pga, uint32_t freq,
                  const char *prog, float complex *z)
{
    /* the CAL corrections for where it listens: DC, IQ imbalance (with the
     * PGA gain the AGC set) */
    const float complex cdc = cal_tab_at(&ctab->rxdc, freq), ciq = cal_rx_iq(ctab, freq, rx_agc_pga(agc, pga));
    int w = snd_pcm_wait(f->p, 200);
    snd_pcm_sframes_t n;

    if (w == 0)
        return 0;
    n = w < 0 ? w : snd_pcm_readi(f->p, f->raw, RX_BLOCK);
    if (n < 0) {
        if (snd_pcm_recover(f->p, (int)n, 1) < 0)
            return -1;
        snd_pcm_start(f->p);
        return 0;
    }
    rx_level_feed(prog, f->raw, (unsigned)n);
    rx_agc_poll(agc);
    for (snd_pcm_sframes_t i = 0; i < n; i++) {
        float complex x = f->raw[2 * i] / 2147483648.0f + I * (f->raw[2 * i + 1] / 2147483648.0f);

        f->pw += crealf(x) * crealf(x) + cimagf(x) * cimagf(x);
        x = cal_iq(x - cdc, ciq);
        /* what CAL leaves of the DC (drift, gain steps), about 2.7 s. The
         * former 40 ms (2e-4) took away a carrier within a few Hz of the
         * channel: AM lost it (the audio distorted), an FM carrier sank */
        f->dc += 3e-6 * (x - f->dc);
        z[i] = (float complex)(x - f->dc);
    }
    f->pcnt += n;
    return (int)n;
}

double rx_front_level(struct rx_front *f)
{
    double db = 10 * log10(f->pw / (f->pcnt ? f->pcnt : 1) + 1e-15);

    f->pw = 0;
    f->pcnt = 0;
    return db;
}

void rx_front_close(struct rx_front *f)
{
    if (f->p) {
        snd_pcm_drop(f->p);
        snd_pcm_close(f->p);
    }
    f->p = NULL;
}

/* ---- FM ------------------------------------------------------------------- */

void rx_fm_channel(struct dsp_cdec *c, bool wide)
{
    static float ch[201];

    dsp_lowpass(ch, 201, (wide ? 8500.0f : 6000.0f) / RX_RATE, 1);
    dsp_cdec_init(c, RX_RATE / RX_IF_RATE, ch, 201);
}

/* the noise measure below which the squelch opens, by level. Measured
 * against the audio S+N/N (B210, 1 kHz at 1.5 kHz deviation, 2026-12-22):
 * 0.01 17 dB, 0.03 11 dB, 0.07 10 dB, 0.25 4.5 dB, 0.38 2 dB, 0.7 below
 * 1 dB, no signal 1.1. The levels open from about 2, 3, 4.5, 6, 8, 10, 12,
 * 15 and 18 dB (they were 0.5 to 10.5 dB, and 3 opened on noise) */
static const float sq_thr[10] = { 9, 0.38f, 0.30f, 0.21f, 0.15f, 0.10f, 0.07f, 0.035f, 0.02f, 0.01f };

void rx_sq_init(struct rx_sq *s)
{
    memset(s, 0, sizeof(*s));
    s->noise = 1;   /* no signal until measured: the squelch stays shut */
    s->settle = 10; /* 200 ms: the first blocks of the chip can be silent */
}

bool rx_sq_push(struct rx_sq *s, float f, float complex y, float dev, int level)
{
    float dd = f - 2 * s->d1 + s->d2;

    s->d2 = s->d1;
    s->d1 = f;
    s->nacc += dd * dd;
    s->yacc += crealf(y) * crealf(y) + cimagf(y) * cimagf(y);
    if (++s->nn < RX_IF_RATE / 50) /* 20 ms */
        return false;
    /* no signal reads about 1 (measured 2026-12-05: 0.30 with 0.33, the
     * channel filter narrows the noise), full quieting 0 */
    float ref = (float)(RX_IF_RATE / dev) * (RX_IF_RATE / dev) * 0.10f;
    float v = (float)(s->nacc / s->nn) / ref;
    /* a silent block (no samples yet, DC only) is no signal, not a quieted one */
    if (s->yacc / s->nn < 1e-14)
        v = 1;
    /* light smoothing: the squelch follows the carrier within one or two
     * blocks, the hysteresis and the tail keep it from flapping */
    s->noise += (v < s->noise ? 0.6f : 0.5f) * (v - s->noise);
    s->nacc = 0;
    s->yacc = 0;
    s->nn = 0;
    bool was = s->open;
    long ms = (long)(rx_mono_ns() / 1000000LL);
    if (s->settle > 0)
        s->settle--;
    else if (level == 0)
        s->open = true;
    else if (s->noise < sq_thr[level]) {
        s->open = true;
        s->closing = 0;
    } else if (s->open && s->noise > 1.3f * sq_thr[level]) {
        if (!s->closing)
            s->closing = ms;
        else if (ms - s->closing > 150) /* the tail */
            s->open = false;
    }
    return s->open != was;
}
